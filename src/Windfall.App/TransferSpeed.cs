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

    internal const string Header = "direction,items,file_bytes,body_bytes,elapsed_ms,consent_wait_ms";
    internal string Row => FormattableString.Invariant(
        $"{(Sending ? "send" : "receive")},{Items},{FileBytes},{BodyBytes},{Elapsed.TotalMilliseconds:F3},{ConsentWait.TotalMilliseconds:F3}");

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
