using System.Diagnostics;
using System.Globalization;
using Windfall.Protocol.Compression;
using Windfall.Protocol.Http;

namespace Windfall.Protocol;

/// <summary>
/// How far one upload got, and whether it may end without the chunked body's closing chunk.
///
/// HOW FAR. Every failed field upload so far ended "Connection closed before a chunk header",
/// and that line cannot say whether the archive had all arrived. So a failure is logged with
/// the body bytes received, the members read whole, whether the cpio trailer was reached and
/// what followed it, and where the compressed stream stood.
///
/// THE CLOSING CHUNK. A complete archive is answered without its closing chunk once nothing
/// has arrived for <see cref="AirDropReceiverOptions.ClosingChunkGrace"/>. The lead is
/// omdrop-plugin PR #41: on slow Intel links an iPhone sometimes sends the whole /Upload body
/// but never the final 0-chunk, then waits for an answer, and their receiver timed out in 4 of
/// 7 tries with a 34 MB video until it answered complete archives anyway. Our failures stall
/// near where a success would finish and end when the phone gives up about two minutes later,
/// which would fit. It is a HYPOTHESIS until a field log shows "upload complete (no closing
/// chunk)"; see docs/protocol-notes.md, 2026-10-31.
///
/// "Complete" is held to the archive's own end, not to a pause. The cpio trailer must have
/// been read, nothing may have followed it, and the decoder must be between DVZip blocks with
/// every block it began read whole, each zlib one to its checksum. A raw cpio body needs only
/// the first two. A gzip body is never ended early: its end lies inside GZipStream, where it
/// cannot be seen, and gzip comes from opendrop and our own sender, never yet from an iPhone.
/// An archive cut short, or one with bytes after its trailer, still waits for the body to end,
/// as before, and fails when the connection does.
///
/// WHY FIVE SECONDS. The wait starts only once the archive is whole, and all that should
/// follow then is five bytes, "0\r\n\r\n". It is long enough for a last segment that was lost
/// to be sent again, and short against the two minutes or so the phone waits before giving
/// up (sessions 12 and 13). Answering too soon costs little: the files are complete, and a
/// closing chunk that comes later meets a closed connection. omdrop waits 3 s.
/// </summary>
internal sealed class UploadProgress(WatchedBodyStream body, TimeSpan grace, HttpHeaders headers)
{
    private string _encoding = "encoding not yet known";
    private DvZipReadStream? _dvzip;
    private bool _endsAtTrailer;
    private long _afterTrailer;
    private bool _afterTrailerAllNul = true;

    public int MembersComplete { get; private set; }
    public bool TrailerReached { get; private set; }

    /// <summary>True when the upload was taken as complete without its closing chunk.</summary>
    public bool EndedWithoutClosingChunk { get; private set; }

    /// <summary>Records what the body turned out to be, once its first bytes have been read.</summary>
    public void Decoding(Stream decoded, bool isGzip, bool isRawCpio)
    {
        _dvzip = decoded as DvZipReadStream;
        _encoding = isRawCpio ? "raw cpio" : isGzip ? "gzip, whose end cannot be seen here" : "dvzip";
        _endsAtTrailer = !isGzip;
    }

    public void MemberComplete() => MembersComplete++;

    /// <summary>
    /// Reads what follows the trailer to the end of the body, as the receiver always has, but
    /// stops waiting for the closing chunk once the archive is plainly complete and nothing has
    /// arrived for the grace period. Throws as before when the body fails.
    /// </summary>
    public async Task ReadPastTrailerAsync(Stream archive, CancellationToken ct)
    {
        TrailerReached = true;

        using var stop = CancellationTokenSource.CreateLinkedTokenSource(ct);
        Task drain = archive.CopyToAsync(new AfterTrailer(this), stop.Token);

        // Polled rather than signalled: the conditions sit in three layers of streams, and
        // a check a few times a second costs nothing beside a transfer measured in seconds.
        TimeSpan poll = TimeSpan.FromMilliseconds(Math.Clamp(grace.TotalMilliseconds / 5, 10, 250));

        while (!drain.IsCompleted)
        {
            await Task.WhenAny(drain, Task.Delay(poll, ct));
            ct.ThrowIfCancellationRequested();

            if (drain.IsCompleted || !IsCompleteWithoutClosingChunk()) continue;

            stop.Cancel();

            if (drain.IsCompletedSuccessfully) break; // the closing chunk came after all

            // The read still waiting for the closing chunk is left behind; the connection
            // closes under it once the 200 is out. Its failure is expected and unwanted.
            _ = drain.ContinueWith(
                static t => _ = t.Exception,
                CancellationToken.None,
                TaskContinuationOptions.OnlyOnFaulted | TaskContinuationOptions.ExecuteSynchronously,
                TaskScheduler.Default);

            EndedWithoutClosingChunk = true;
            return;
        }

        try
        {
            await drain;
        }
        catch (AirDropHttpException ex) when (ex.EofBetweenChunks && !ct.IsCancellationRequested
            && TrailerReached && MembersComplete > 0 && _afterTrailer == 0
            && _dvzip is { BetweenBlocks: true } && MatchesDeclaredSize())
        {
            // No more bytes can arrive. Recover only a complete DVZip archive
            // with an independent byte count and a missing HTTP terminator.
            EndedWithoutClosingChunk = true;
        }
    }

    private bool MatchesDeclaredSize() =>
        headers.Count(h => h.Key.Equals("TotalBytes", StringComparison.OrdinalIgnoreCase)) == 1
        && long.TryParse(headers["TotalBytes"], NumberStyles.None, CultureInfo.InvariantCulture, out long length)
        && length == body.Received;

    private bool IsCompleteWithoutClosingChunk() =>
        _endsAtTrailer
        && TrailerReached
        && _afterTrailer == 0
        && (!headers.Contains("TotalBytes") || MatchesDeclaredSize())
        && (_dvzip is null || _dvzip.AwaitingBlock)
        && body.QuietFor >= grace;

    /// <summary>The line logged when an upload fails, saying how far it got.</summary>
    public string DescribeFailure()
    {
        string trailer = !TrailerReached ? "trailer not reached"
            : _afterTrailer == 0 ? "trailer reached"
            : $"trailer reached, then {_afterTrailer:N0} more bytes{(_afterTrailerAllNul ? ", all NUL" : "")}";

        return $"upload failed after {body.Received:N0} body bytes: {MembersComplete} member(s) complete, " +
            $"{trailer}, {_dvzip?.DescribeState() ?? _encoding}";
    }

    /// <summary>Counts what the archive holds after its trailer, and keeps none of it.</summary>
    private sealed class AfterTrailer(UploadProgress progress) : Stream
    {
        public override void Write(ReadOnlySpan<byte> buffer)
        {
            progress._afterTrailer += buffer.Length;
            if (progress._afterTrailerAllNul && buffer.ContainsAnyExcept((byte)0)) progress._afterTrailerAllNul = false;
        }

        public override void Write(byte[] buffer, int offset, int count) => Write(buffer.AsSpan(offset, count));

        public override ValueTask WriteAsync(ReadOnlyMemory<byte> buffer, CancellationToken ct = default)
        {
            Write(buffer.Span);
            return ValueTask.CompletedTask;
        }

        public override bool CanRead => false;
        public override bool CanSeek => false;
        public override bool CanWrite => true;
        public override long Length => throw new NotSupportedException();
        public override long Position { get => throw new NotSupportedException(); set => throw new NotSupportedException(); }
        public override void Flush() { }
        public override int Read(byte[] buffer, int offset, int count) => throw new NotSupportedException();
        public override long Seek(long offset, SeekOrigin origin) => throw new NotSupportedException();
        public override void SetLength(long value) => throw new NotSupportedException();
    }
}

/// <summary>
/// The upload body as the HTTP layer delivers it, counted, and timed while a read waits. Sits
/// directly on the body, below the limit and the decoder, so the count is the sender's bytes
/// and the wait is the network's.
/// </summary>
internal sealed class WatchedBodyStream(Stream inner) : Stream
{
    private long _received;
    private long _waitingSince = -1;

    public long Received => Interlocked.Read(ref _received);

    /// <summary>How long the read in progress has waited; zero when none is waiting.</summary>
    public TimeSpan QuietFor
    {
        get
        {
            long since = Volatile.Read(ref _waitingSince);
            return since < 0 ? TimeSpan.Zero : Stopwatch.GetElapsedTime(since);
        }
    }

    public override async ValueTask<int> ReadAsync(Memory<byte> buffer, CancellationToken ct = default)
    {
        Volatile.Write(ref _waitingSince, Stopwatch.GetTimestamp());

        try
        {
            int read = await inner.ReadAsync(buffer, ct);
            Interlocked.Add(ref _received, read);
            return read;
        }
        finally
        {
            Volatile.Write(ref _waitingSince, -1);
        }
    }

    public override int Read(byte[] buffer, int offset, int count) =>
        ReadAsync(buffer.AsMemory(offset, count)).AsTask().GetAwaiter().GetResult();

    public override bool CanRead => true;
    public override bool CanSeek => false;
    public override bool CanWrite => false;
    public override long Length => throw new NotSupportedException();
    public override long Position { get => Received; set => throw new NotSupportedException(); }
    public override void Flush() { }
    public override long Seek(long offset, SeekOrigin origin) => throw new NotSupportedException();
    public override void SetLength(long value) => throw new NotSupportedException();
    public override void Write(byte[] buffer, int offset, int count) => throw new NotSupportedException();
}
