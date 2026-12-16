using System.IO;

namespace Windfall.App;

// No file names, peer identifiers or contents. Decimal MB/s is based on
// original file bytes, not compressed payload size or the radio link rate.
internal readonly record struct TransferSpeed(bool Sending, int Items, long FileBytes,
    long BodyBytes, TimeSpan Elapsed, TimeSpan ConsentWait, TimeSpan? MaxWriteGap = null)
{
    internal double MegabytesPerSecond =>
        Elapsed > TimeSpan.Zero ? FileBytes / 1_000_000d / Elapsed.TotalSeconds : 0;

    internal string Summary => Elapsed.TotalMilliseconds < 100 || FileBytes == 0
        ? "" : FormattableString.Invariant($" · {Elapsed.TotalSeconds:0.00} s · {MegabytesPerSecond:0.00} MB/s");

    internal const string Header = "direction,items,file_bytes,body_bytes,elapsed_ms,consent_wait_ms,outcome,body_bytes_written,max_write_gap_ms,request_flushed";
    internal string Row => FormatRow("completed", Sending ? BodyBytes : null, Sending ? 1 : null);

    // The receiver rolls back the entire selection on failure. Count only
    // encoded bytes read, with zero saved items and zero saved file bytes.
    internal static string InterruptedReceiveRow(Windfall.Protocol.AirDropReceiveFailure failure) =>
        new TransferSpeed(false, 0, 0, failure.BodyBytes, failure.ReadDuration, failure.ConsentWaitDuringUpload)
            .FormatRow(failure.TrailerReached ? "receive_after_trailer" : "receive_incomplete", null, null);

    private string FormatRow(string outcome, long? written, int? flushed) => FormattableString.Invariant(
        $"{(Sending ? "send" : "receive")},{Items},{FileBytes},{BodyBytes},{Elapsed.TotalMilliseconds:F3},{ConsentWait.TotalMilliseconds:F3},{outcome},{written},{MaxWriteGap?.TotalMilliseconds:F3},{flushed}");

    // Never put the exception text in the CSV. A peer may include arbitrary
    // identifying information in an HTTP error.
    internal (string Row, string Message) Interrupted(long written, Exception error, bool radioStopped,
        bool requestWritten)
    {
        var (outcome, reason) = error switch
        {
            _ when radioStopped => ("radio_stopped", "The USB radio stopped. Reopen Windfall."),
            TimeoutException => ("idle", requestWritten ? "No reply for 90 seconds." : "No upload progress for 90 seconds."),
            Windfall.Protocol.Http.AirDropHttpException => ("response", "AirDrop did not confirm the upload."),
            _ when IsClosedPipe(error) => ("pipe_closed", "The connection to the local AirDrop helper closed."),
            IOException => ("io", "The upload connection or file stream closed."),
            _ => ("failed", "The upload was interrupted.")
        };
        string stage = requestWritten ? "Waiting for confirmation" :
            written == BodyBytes ? "Finishing the upload on this PC" :
            $"Upload at {Math.Min(99, 100 * written / Math.Max(1, BodyBytes))}% on this PC";
        string message = $"{stage} after {Elapsed.TotalSeconds:0.0} s. {reason} " +
            "Check your phone for the file before trying again.";
        return (FormatRow(outcome, written, requestWritten ? 1 : 0), message);
    }

    // SslStream can wrap a Windows broken, closing or disconnected pipe.
    // Keep the diagnostic independent of the Windows display language.
    private static bool IsClosedPipe(Exception? error)
    {
        for (; error is not null; error = error.InnerException)
            if (error is IOException && (uint)error.HResult is 0x8007006D or 0x800700E8 or 0x800700E9)
                return true;
        return false;
    }

    internal static StreamWriter CreateLog()
    {
        var path = Path.Combine(Environment.CurrentDirectory, $"Windfall-speed-{Guid.NewGuid():N}.csv");
        var log = new StreamWriter(new FileStream(path, FileMode.CreateNew, FileAccess.Write, FileShare.Read))
        {
            AutoFlush = true
        };
        try { log.WriteLine(Header); return log; }
        catch { log.Dispose(); throw; }
    }
}
