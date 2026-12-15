using System.IO;

namespace Windfall.App;

// No file names, peer identifiers or contents. Decimal MB/s is based on
// original file bytes, not compressed payload size or the radio link rate.
internal readonly record struct TransferSpeed(bool Sending, int Items, long FileBytes,
    long BodyBytes, TimeSpan Elapsed, TimeSpan ConsentWait)
{
    internal double MegabytesPerSecond =>
        Elapsed > TimeSpan.Zero ? FileBytes / 1_000_000d / Elapsed.TotalSeconds : 0;

    internal string Summary => Elapsed.TotalMilliseconds < 100 || FileBytes == 0
        ? "" : FormattableString.Invariant($" · {Elapsed.TotalSeconds:0.00} s · {MegabytesPerSecond:0.00} MB/s");

    internal const string Header = "direction,items,file_bytes,body_bytes,elapsed_ms,consent_wait_ms,outcome,body_bytes_written";
    internal string Row => FormatRow("completed", Sending ? BodyBytes : null);

    private string FormatRow(string outcome, long? written) => FormattableString.Invariant(
        $"{(Sending ? "send" : "receive")},{Items},{FileBytes},{BodyBytes},{Elapsed.TotalMilliseconds:F3},{ConsentWait.TotalMilliseconds:F3},{outcome},{written}");

    // Never put the exception text in the CSV. A peer may include arbitrary
    // identifying information in an HTTP error.
    internal (string Row, string Message) Interrupted(long written, Exception error, bool radioStopped)
    {
        var (outcome, reason) = error switch
        {
            TimeoutException => ("idle", "No upload progress for 90 seconds."),
            _ when radioStopped => ("radio_stopped", "The USB radio stopped. Reopen Windfall."),
            Windfall.Protocol.Http.AirDropHttpException => ("response", "AirDrop did not confirm the upload."),
            IOException => ("io", "The upload connection or file stream closed."),
            _ => ("failed", "The upload was interrupted.")
        };
        string stage = written == BodyBytes ? "Waiting for confirmation" :
            $"Upload at {Math.Min(99, 100 * written / Math.Max(1, BodyBytes))}% on this PC";
        string message = $"{stage} after {Elapsed.TotalSeconds:0.0} s. {reason} " +
            "Check your phone for the file before trying again.";
        return (FormatRow(outcome, written), message);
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
