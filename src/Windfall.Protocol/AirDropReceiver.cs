using System.Diagnostics;
using System.Globalization;
using Windfall.Protocol.Archive;
using Windfall.Protocol.Compression;
using Windfall.Protocol.Discovery;
using Windfall.Protocol.Http;
using Windfall.Protocol.Plist;

namespace Windfall.Protocol;

public sealed class AirDropReceiverOptions
{
    public string ComputerName { get; init; } = "Windfall";
    public string ModelName { get; init; } = "Windows";
    public required string DownloadDirectory { get; init; }
    public AirDropReceiverFlags Flags { get; init; } = AirDropReceiverFlags.SupportsDvZip;

    /// <summary>
    /// Decides whether to accept a transfer. This is the security boundary of the whole
    /// protocol: TLS authenticates nobody, so a human saying yes is the only thing
    /// standing between an arbitrary peer on the link and the download directory.
    /// </summary>
    public required Func<AirDropAskRequest, CancellationToken, Task<bool>> ConsentHandler { get; init; }

    /// <summary>
    /// Receives one line per notable step of an upload: which encoding arrived, with its
    /// first bytes, and each archive member. Optional; the protocol behaves the same
    /// without it. It exists because some facts can only be observed during a real
    /// device's transfer. The first iPhone upload failed before anyone could tell which
    /// encoding it had used.
    /// </summary>
    public Action<string>? Log { get; init; }

    /// <summary>Failure counters for approved uploads, without file or peer details.</summary>
    public Action<AirDropReceiveFailure>? ReceiveFailed { get; init; }

    public const long DefaultMaxExtractedBytes = 8L * 1024 * 1024 * 1024;

    /// <summary>The most an /Upload body may be as sent, before decompression.</summary>
    public long MaxUploadBytes { get; init; } = 8L * 1024 * 1024 * 1024;
    public int MaxAskBodyBytes { get; init; } = 1024 * 1024;

    /// <summary>
    /// The most an upload may unpack to, cpio headers included. Separate from
    /// <see cref="MaxUploadBytes"/> because the two are different quantities: deflate
    /// reaches about a thousand to one, so a body well inside the upload limit can still
    /// inflate without bound. Checked against each member's declared size as its header
    /// arrives, so a member that cannot fit is refused before any of it is written, and
    /// against the unpacked bytes as they are read, which catches what no header declares.
    /// </summary>
    public long MaxExtractedBytes { get; init; } = DefaultMaxExtractedBytes;

    /// <summary>
    /// The most members one archive may hold. Without it a bomb needs no large file at all:
    /// a million empty members is a million files, and the bookkeeping for each is memory.
    /// </summary>
    public int MaxArchiveMembers { get; init; } = 100_000;

    /// <summary>
    /// Answers /Ask with 200 before reading its body, then asks for consent before reading
    /// the upload. Without this, iOS times out the /Ask round trip on a slow AWDL link and
    /// reports a decline; with it, the same transfers succeed, which is why it is on by
    /// default. The cost is that the sender learns of a refusal at /Upload rather than at
    /// /Ask. See <see cref="AirDropReceiver"/>.
    /// </summary>
    public bool EarlyAskReply { get; init; } = true;

    /// <summary>
    /// How long a complete upload waits for its closing chunk before it is answered without
    /// one. See <see cref="UploadProgress"/> for what counts as complete, and why five seconds.
    /// </summary>
    public TimeSpan ClosingChunkGrace { get; init; } = TimeSpan.FromSeconds(5);
}

public readonly record struct AirDropReceiveFailure(long BodyBytes, TimeSpan ReadDuration,
    TimeSpan ConsentWaitDuringUpload, bool TrailerReached);

public sealed record AirDropTransferResult(IReadOnlyList<string> Files, long TotalBytes)
{
    public long BodyBytes { get; init; }
    public TimeSpan ReadDuration { get; init; }
    public TimeSpan ConsentWaitDuringUpload { get; init; }
}

/// <summary>
/// The receiving half of AirDrop: /Discover, /Ask and /Upload over one TLS connection.
///
/// THE STATE MACHINE IS THE SECURITY MODEL. /Upload is refused unless /Ask was accepted
/// on this same connection. Without that rule a peer could skip straight to /Upload and
/// write files with no consent prompt at all, which is why the connection has to be
/// owned rather than handed to a pooling HTTP client that might move requests around.
/// </summary>
public sealed class AirDropReceiver(AirDropReceiverOptions options)
{
    private enum State { Fresh, Accepted }

    public AirDropReceiverFlags Flags => options.Flags;

    /// <summary>
    /// Serves one already-authenticated connection until the peer disconnects, or until an
    /// upload has been answered, after which the receiver closes it.
    /// </summary>
    public async Task<AirDropTransferResult?> HandleConnectionAsync(Stream tlsStream, CancellationToken ct = default)
    {
        await using var connection = new HttpConnection(tlsStream, ownsStream: false);

        var state = State.Fresh;
        AirDropAskRequest? accepted = null;
        AirDropTransferResult? result = null;

        // Set only in early-ask mode, where the answer to /Ask goes out before anyone has
        // been asked. It carries the decision that is still being made, and /Upload waits
        // on it before reading anything.
        Task<bool>? pendingConsent = null;

        bool reset = false;

        while (await NextRequestAsync() is { } head)
        {
            // Compare on the path only; a peer may append a query string.
            string path = head.Target.Split('?', 2)[0].TrimEnd('/');

            // Logged as it arrives, not when the connection ends. A peer can keep the
            // connection open after a transfer, and a CLI that reports only at close then
            // looks idle while requests are still coming in.
            options.Log?.Invoke($"request {PeerText.Printable(head.Method)} {PeerText.Printable(path)} ({DescribeBody(head.Headers)})");

            switch (path)
            {
                case "/Discover":
                    await connection.ReadBodyAsync(head.Headers, options.MaxAskBodyBytes, ct);
                    options.Log?.Invoke("-> 200");
                    await RespondPlistAsync(connection, 200, "OK",
                        new AirDropReceiverIdentity(options.ComputerName, options.ModelName).ToPlist(), ct);
                    break;

                case "/Ask":
                {
                    if (options.EarlyAskReply)
                    {
                        (state, accepted, pendingConsent) = await HandleEarlyAskAsync(connection, head.Headers, ct);
                        break;
                    }

                    // Timed because this round trip takes seconds over AWDL and sits right
                    // on the edge of iOS's patience: an /Ask answered too late shows on the
                    // phone as a decline. The parts are timed apart so the blame is visible
                    // — reading the body, which carries the preview image, then the consent
                    // decision, then writing the reply.
                    var askTimer = Stopwatch.StartNew();

                    byte[] body = await connection.ReadBodyAsync(head.Headers, options.MaxAskBodyBytes, ct);
                    long bodyMs = askTimer.ElapsedMilliseconds;

                    options.Log?.Invoke($"/Ask body: {body.Length:N0} bytes read in {bodyMs:N0} ms");

                    if (BinaryPlistReader.Parse(body) is not IReadOnlyDictionary<string, object?> plist)
                        throw new AirDropHttpException("/Ask body was not a plist dictionary.");

                    AirDropAskRequest request = AirDropAskRequest.FromPlist(plist);

                    long consentStart = askTimer.ElapsedMilliseconds;

                    if (await options.ConsentHandler(request, ct))
                    {
                        state = State.Accepted;
                        accepted = request;

                        long consentMs = askTimer.ElapsedMilliseconds - consentStart;

                        await RespondPlistAsync(connection, 200, "OK",
                            new AirDropReceiverIdentity(options.ComputerName, options.ModelName).ToPlist(), ct);

                        long replyMs = askTimer.ElapsedMilliseconds - consentStart - consentMs;

                        options.Log?.Invoke(
                            $"-> 200 accepted (body {bodyMs:N0} ms, consent {consentMs:N0} ms, reply {replyMs:N0} ms, total {askTimer.ElapsedMilliseconds:N0} ms)");
                    }
                    else
                    {
                        // Apple signals refusal with 401. It does not mean "authenticate
                        // and retry" here; it means the human said no.
                        state = State.Fresh;
                        accepted = null;
                        options.Log?.Invoke("-> 401 declined");
                        await connection.WriteResponseAsync(401, "Unauthorized", new HttpHeaders(), ReadOnlyMemory<byte>.Empty, ct);
                    }

                    break;
                }

                case "/Upload":
                {
                    if (state != State.Accepted || accepted is null)
                    {
                        options.Log?.Invoke("-> 401: /Upload without an accepted /Ask on this connection");
                        // Drain so the connection stays framed, then refuse.
                        await using (Stream ignored = connection.OpenBody(head.Headers))
                            await ignored.CopyToAsync(Stream.Null, ct);

                        await connection.WriteResponseAsync(401, "Unauthorized", new HttpHeaders(), ReadOnlyMemory<byte>.Empty, ct);
                        break;
                    }

                    bool noClosingChunk;
                    (result, noClosingChunk) = await ReceiveUploadAsync(connection, head.Headers, accepted, pendingConsent, ct);

                    if (result is null)
                    {
                        // Early-ask only: the person said no after /Ask was answered. The upload
                        // body is still unread in the connection, so no further request can be
                        // framed after it: answer, then end the connection.
                        options.Log?.Invoke("-> 401: declined after /Ask was answered; nothing read or written; closing");

                        try
                        {
                            await connection.WriteResponseAsync(401, "Unauthorized", new HttpHeaders(), ReadOnlyMemory<byte>.Empty, ct);
                        }
                        catch (IOException)
                        {
                            // A sender already gone needs no refusal; the close below tells
                            // one that is still sending.
                        }

                        return null;
                    }

                    options.Log?.Invoke(
                        $"upload complete{(noClosingChunk ? " (no closing chunk)" : "")}: {result.Files.Count} file(s), {result.TotalBytes:N0} bytes -> 200");

                    // The connection ends with this answer, and the answer says so. omdrop-plugin
                    // PR #69 saw an iPhone keep showing "Sending" while a receiver held a finished
                    // upload's connection open, and "Sent" once the 200 carried Connection: close
                    // and the connection closed. An upload answered without its closing chunk
                    // leaves the connection's framing unknown, so nothing more could be read from
                    // it anyway. Nothing is lost: an iPhone sends a share of several items as one
                    // archive (session 5, 2026-09-16), and a second /Upload would need an /Ask
                    // of its own. iOS ends idle connections with a reset (see NextRequestAsync),
                    // which is why the loop treats one between requests as the peer leaving;
                    // closing first simply means that wait never starts after an upload.
                    var closing = new HttpHeaders();
                    closing.Set("Connection", "close");

                    try
                    {
                        await connection.WriteResponseAsync(200, "OK", closing, ReadOnlyMemory<byte>.Empty, ct);
                    }
                    catch (IOException ex)
                    {
                        // The files are already in place: extraction moved them before this
                        // answer was written. A peer that hangs up first does not unsave them,
                        // and letting this throw would report a transfer that arrived as one
                        // that failed. The sender may well show it as failed; this side says what
                        // actually happened.
                        options.Log?.Invoke(
                            $"saved, but the peer was gone before the 200 reached it: {PeerText.Printable(ex.Message)}");
                        return result;
                    }

                    options.Log?.Invoke("connection closed after the upload");
                    return result;
                }

                default:
                    await connection.ReadBodyAsync(head.Headers, options.MaxAskBodyBytes, ct);
                    options.Log?.Invoke("-> 404");
                    await connection.WriteResponseAsync(404, "Not Found", new HttpHeaders(), ReadOnlyMemory<byte>.Empty, ct);
                    break;
            }
        }

        options.Log?.Invoke(reset ? "connection reset by peer between requests" : "connection closed by peer");
        return result;

        // iOS ends a connection with a reset rather than a close: every /Discover connection
        // in sessions 11 and 12 ended that way. Between requests nothing is in flight, so it is
        // the peer leaving, not a failure. Reported as an error, it put a line indistinguishable
        // from a real failure after every successful /Discover. A reset in the middle of a
        // request still throws from wherever the request was being read.
        async Task<HttpRequestHead?> NextRequestAsync()
        {
            try
            {
                return await connection.ReadRequestHeadAsync(ct);
            }
            catch (IOException ex) when (IsReset(ex))
            {
                reset = true;
                return null;
            }
        }
    }

    private static bool IsReset(Exception ex)
    {
        for (Exception? e = ex; e is not null; e = e.InnerException)
        {
            if (e is System.Net.Sockets.SocketException
                { SocketErrorCode: System.Net.Sockets.SocketError.ConnectionReset or System.Net.Sockets.SocketError.ConnectionAborted })
            {
                return true;
            }
        }

        return false;
    }

    /// <summary>
    /// Early-ask: answer /Ask before reading its body, then ask the person while the upload
    /// is already arriving.
    ///
    /// Measured against iOS 27 (2026-09-19/20). The /Ask body is ~97% preview image and
    /// takes 3–19 s to arrive over an AWDL link this slow. iOS runs a timer on the /Ask
    /// round trip, and an answer that waits for the body lands too late: every such transfer
    /// came back as "Declined" on the phone. Replying first stops that clock — three of
    /// three succeeded afterwards, including one whose body took 8.3 s.
    ///
    /// It does *not* save the preview transfer. iOS sends the whole body regardless, so the
    /// RFC 9110 permission for a client to stop uploading after a final response is either
    /// unimplemented or unused here. The win is purely in the timing of the answer.
    ///
    /// Consent therefore moves rather than disappears. The 200 only says "go ahead and
    /// send"; the decision that matters is whether the upload is read, and /Upload waits on
    /// the returned task before reading any of it. Declining refuses it unread: a 401 the
    /// moment /Upload arrives, then the connection closes, and nothing reaches the disk. An
    /// unapproved sender gets exactly what it gets
    /// without early-ask: the /Ask body, capped at <see cref="AirDropReceiverOptions.MaxAskBodyBytes"/>.
    ///
    /// The first version read the upload while the prompt was open and decided only before
    /// the write. That made a stranger able to fill our memory with an archive of any size
    /// before anyone said yes, which ruled it out as a default.
    ///
    /// NOT MEASURED: how long iOS tolerates an upload held back by TCP while a person
    /// decides. Every field session so far auto-accepted, so none of them waited.
    /// </summary>
    private async Task<(State, AirDropAskRequest?, Task<bool>?)> HandleEarlyAskAsync(
        HttpConnection connection, HttpHeaders headers, CancellationToken ct)
    {
        options.Log?.Invoke("early-ask: answering 200 before reading the body; the upload waits for consent");

        await RespondPlistAsync(connection, 200, "OK",
            new AirDropReceiverIdentity(options.ComputerName, options.ModelName).ToPlist(), ct);

        var timer = Stopwatch.StartNew();

        // If a sender ever does stop writing without a terminating chunk, the body read
        // would block forever, so the drain is bounded.
        using var drain = CancellationTokenSource.CreateLinkedTokenSource(ct);
        drain.CancelAfter(TimeSpan.FromSeconds(30));

        try
        {
            byte[] body = await connection.ReadBodyAsync(headers, options.MaxAskBodyBytes, drain.Token);

            options.Log?.Invoke(
                $"early-ask: body of {body.Length:N0} bytes arrived {timer.ElapsedMilliseconds:N0} ms after the answer");

            if (BinaryPlistReader.Parse(body) is IReadOnlyDictionary<string, object?> plist)
            {
                AirDropAskRequest request = AirDropAskRequest.FromPlist(plist);

                // Started, not awaited: the prompt runs while the upload streams in.
                Task<bool> consent = StartConsentAsync(request, ct);
                return (State.Accepted, request, consent);
            }

            options.Log?.Invoke("early-ask: the body was not a plist, so there is nothing to consent to");
        }
        catch (OperationCanceledException) when (drain.IsCancellationRequested && !ct.IsCancellationRequested)
        {
            options.Log?.Invoke($"early-ask: no complete body {timer.ElapsedMilliseconds:N0} ms after the answer");
        }
        catch (Exception ex) when (ex is not OperationCanceledException)
        {
            options.Log?.Invoke($"early-ask: body read ended after {timer.ElapsedMilliseconds:N0} ms: {PeerText.Printable(ex.Message)}");
        }

        // No readable request means nothing to put in front of a person, so nothing may be
        // written. The connection still proceeds, so the refusal is observable rather than
        // a silent hang.
        return (State.Accepted,
            new AirDropAskRequest("unknown (early-ask)", "unknown", "", AirDropAskRequest.FinderBundleId, []),
            Task.FromResult(false));
    }

    /// <summary>Runs the consent handler, turning any failure into a refusal.</summary>
    private async Task<bool> StartConsentAsync(AirDropAskRequest request, CancellationToken ct)
    {
        try
        {
            return await options.ConsentHandler(request, ct);
        }
        catch (Exception ex)
        {
            options.Log?.Invoke($"consent failed, treating as declined: {ex.Message}");
            return false;
        }
    }

    /// <summary>
    /// Reads one upload. The result is null when it was declined after /Ask had been answered,
    /// which only happens in early-ask mode, where the answer preceded the decision. The flag
    /// says the upload was taken as complete without its closing chunk; see
    /// <see cref="UploadProgress"/>.
    /// </summary>
    private async Task<(AirDropTransferResult? Result, bool NoClosingChunk)> ReceiveUploadAsync(
        HttpConnection connection,
        HttpHeaders headers,
        AirDropAskRequest? consented,
        Task<bool>? pendingConsent,
        CancellationToken ct)
    {
        // The compression is NOT signalled in a header. opendrop sends only
        // "Content-Type: application/x-cpio" and gzips the body regardless, and an
        // earlier version of this code guessed from our own advertised capability
        // flags — which fed a gzip stream to the DVZip reader, whose first "block
        // length" came out as 0x1F8B0800, the gzip magic read as a big-endian int.
        //
        // All three encodings are self-identifying, so read the bytes instead of
        // guessing. Content-Encoding is still honoured when a peer bothers to send it,
        // but only as a cross-check we log, never as the deciding vote.
        await using Stream rawBody = connection.OpenBody(headers);
        var watched = new WatchedBodyStream(rawBody);
        var limited = new LimitedStream(watched, options.MaxUploadBytes);
        var progress = new UploadProgress(watched, options.ClosingChunkGrace, headers);

        // Early-ask only: the decision is taken before a byte of the upload is read, not
        // after. Reading first would let every unapproved sender make us unpack an archive
        // of any size, and the app serves connections in parallel. Unread,
        // the upload waits in the socket and TCP holds the sender back, so an unapproved
        // sender costs no more than the /Ask body it already had to send.
        long arrived = Stopwatch.GetTimestamp();
        if (pendingConsent is not null && !await pendingConsent)
        {
            // Refused unread, and the caller ends the connection. This used to drain the
            // upload first, so the connection stayed framed and the refusal could arrive as a
            // proper response. Over AWDL that meant receiving a whole declined file at a few
            // KB/s: in session 13 the phone showed "Sending" for about three minutes after a
            // decline, and the drain died with the link, leaving a decline that read in the log
            // exactly like a failed upload. A 401 sent at once, then a close, tells the sender
            // in seconds and takes nothing from it.
            options.Log?.Invoke("declined: the upload is refused unread");
            return (null, false);
        }

        // iOS may already have started sending while the user was deciding.
        long started = Stopwatch.GetTimestamp();
        try
        {
            AirDropTransferResult result = await ReadUploadAsync(limited, progress, consented, ct);
            return (result with
            {
                BodyBytes = watched.Received,
                ReadDuration = Stopwatch.GetElapsedTime(started),
                ConsentWaitDuringUpload = Stopwatch.GetElapsedTime(arrived, started)
            }, progress.EndedWithoutClosingChunk);
        }
        catch (Exception) when (!ct.IsCancellationRequested)
        {
            options.Log?.Invoke(progress.DescribeFailure());
            options.ReceiveFailed?.Invoke(new(watched.Received, Stopwatch.GetElapsedTime(started),
                Stopwatch.GetElapsedTime(arrived, started), progress.TrailerReached));
            throw;
        }
    }

    private async Task<AirDropTransferResult> ReadUploadAsync(
        Stream limited,
        UploadProgress progress,
        AirDropAskRequest? consented,
        CancellationToken ct)
    {
        var prefix = new byte[6];
        int sniffed = 0;

        while (sniffed < prefix.Length)
        {
            int read = await limited.ReadAsync(prefix.AsMemory(sniffed), ct);
            if (read == 0) break;
            sniffed += read;
        }

        Stream body = new PrefixedStream(prefix.AsMemory(0, sniffed), limited);

        // gzip: 1f 8b. cpio newc: the ASCII magic "070701". Anything else is taken as
        // DVZip, whose frame begins with a length rather than a recognisable magic.
        bool isGzip = sniffed >= 2 && prefix[0] == 0x1F && prefix[1] == 0x8B;
        bool isRawCpio = sniffed >= 6
            && prefix[0] == (byte)'0' && prefix[1] == (byte)'7' && prefix[2] == (byte)'0'
            && prefix[3] == (byte)'7' && prefix[4] == (byte)'0' && prefix[5] == (byte)'1';

        // The first bytes settle the question beyond the classification. DVZip should show
        // a four-byte block length followed by a zlib header (78 xx).
        options.Log?.Invoke(
            $"upload: {(isRawCpio ? "raw cpio" : isGzip ? "gzip" : "dvzip")}, first bytes {Convert.ToHexString(prefix, 0, sniffed)}");

        // Decoded as it is unpacked, never held whole. This used to inflate the entire
        // upload into a MemoryStream before extracting it, which put the whole transfer in
        // RAM and set no limit on how far a small compressed body could expand.
        await using Stream decoded = isRawCpio
            ? body
            : AirDropCompression.OpenDecompressor(body, isDvZip: !isGzip, options.Log);

        progress.Decoding(decoded, isGzip, isRawCpio);

        var unpacked = new LimitedStream(decoded, options.MaxExtractedBytes, "Unpacked upload");

        return await ExtractAsync(unpacked, consented, ct, progress);
    }

    /// <summary>A member unpacked but not yet moved into place. Directories have no staged file.</summary>
    private sealed record StagedMember(string Name, string Destination, string? StagedPath, long Size);

    /// <summary>
    /// Unpacks a decompressed cpio archive into the download directory, streaming each
    /// member to disk as it is read.
    ///
    /// ALL OR NOTHING. Members are written into a hidden staging directory inside the
    /// download directory, and moved into place only once the archive has ended cleanly:
    /// its trailer read, and the stream after it read to its end, or found to hold nothing
    /// when the closing chunk does not come. Until then nothing is
    /// visible, and any failure removes everything this upload wrote. The in-memory version
    /// had that property for free, since nothing reached disk until the whole upload had
    /// decompressed. Streaming straight to the destination would trade it away, and over
    /// AWDL a transfer dying part-way is the common case: a share of three photos would
    /// leave one and a half behind. Staging inside the download directory keeps the final
    /// move a rename on one volume.
    ///
    /// Because unpacking streams, "member" lines are logged as each header arrives, before
    /// its content. They say what the archive holds, not what has been saved; only "upload
    /// complete" says that.
    ///
    /// With <paramref name="progress"/>, the members read whole are counted, and the end of
    /// the body may be the archive's own end; see <see cref="UploadProgress"/>.
    /// </summary>
    internal async Task<AirDropTransferResult> ExtractAsync(
        Stream archive,
        AirDropAskRequest? consented,
        CancellationToken ct,
        UploadProgress? progress = null)
    {
        Directory.CreateDirectory(options.DownloadDirectory);

        var reader = new CpioReader(archive);
        var staged = new List<StagedMember>();
        var committed = new List<string>();
        string staging = Path.Combine(options.DownloadDirectory, $".windfall-incoming-{Guid.NewGuid():N}");
        long declared = 0;
        bool complete = false;

        try
        {
            while (await reader.ReadNextAsync(ct) is { } entry)
            {
                options.Log?.Invoke(entry.IsDirectory
                    ? $"member {PeerText.Printable(entry.Name)} (directory)"
                    : $"member {PeerText.Printable(entry.Name)} ({entry.Size:N0} bytes)");

                // iOS 26.6 opens its upload archive with a directory member named ".": the
                // root the archive was built from (observed 2026-09-13). That is the download
                // directory itself, so there is nothing to create. Refusing it, as the first
                // real upload did, failed every transfer from an iPhone. Only a *directory*
                // gets this pass. A file claiming to be the root still reaches
                // ResolveSafePath and is refused there, which is the guard doing its job.
                if (entry.IsDirectory && IsArchiveRoot(entry.Name))
                {
                    progress?.MemberComplete();
                    continue;
                }

                if (staged.Count >= options.MaxArchiveMembers)
                    throw new AirDropHttpException($"Archive holds more than {options.MaxArchiveMembers:N0} members.");

                // Consent covers the names listed in /Ask. Apple's own archives also carry
                // members outside that list, the root skipped above among them, so a
                // mismatch is reported rather than refused. Reported, though: a person
                // agreeing to these files is the only thing standing behind writing them.
                // It cannot be raised at the prompt instead: the archive is read only after
                // the decision, so its members are unknown while the person is deciding.
                // Matched on the names as sent, before SafeName touches them.
                if (consented is not null && !IsConsented(consented, entry.Name))
                    options.Log?.Invoke($"member {PeerText.Printable(entry.Name)} was not in the accepted /Ask list");

                // Resolved before any content is read, so a member aimed outside the
                // download directory is refused without a byte of it touching the disk.
                string destination = ResolveSafePath(options.DownloadDirectory, entry.Name);

                if (SafeName(entry.Name) != entry.Name)
                {
                    options.Log?.Invoke(
                        $"member {PeerText.Printable(entry.Name)} is named " +
                        $"{Path.GetRelativePath(options.DownloadDirectory, destination)} on disk; " +
                        "control or direction characters were replaced");
                }

                if (entry.IsDirectory)
                {
                    staged.Add(new StagedMember(entry.Name, destination, null, 0));
                    progress?.MemberComplete();
                    continue;
                }

                // The size is the peer's claim, but the reader holds the member to it, so
                // the running total bounds what can be written. Checked before the content,
                // a header claiming four gigabytes costs nothing but the header.
                declared += entry.Size;

                if (declared > options.MaxExtractedBytes)
                {
                    throw new AirDropHttpException(
                        $"Archive members declare {declared:N0} bytes, over the {options.MaxExtractedBytes:N0} byte limit.");
                }

                if (!Directory.Exists(staging)) CreateStagingDirectory(staging);

                string stagedPath = Path.Combine(staging, staged.Count.ToString(CultureInfo.InvariantCulture));

                await using (var file = new FileStream(
                    stagedPath, FileMode.CreateNew, FileAccess.Write, FileShare.None, 81920, useAsync: true))
                {
                    await reader.CopyContentToAsync(file, ct);
                }

                staged.Add(new StagedMember(entry.Name, destination, stagedPath, entry.Size));
                progress?.MemberComplete();
            }

            // The trailer is not the end of the body. What follows it is read too: an upload
            // cut off after its trailer is still a failed upload, bytes smuggled after it
            // still count against the unpacked limit, and DVZip's summary line is written
            // only when its stream ends. The one exception is a sender that has sent the
            // whole archive and nothing after it, and then goes quiet without the closing
            // chunk; UploadProgress decides that.
            if (progress is null)
                await archive.CopyToAsync(Stream.Null, ct);
            else
                await progress.ReadPastTrailerAsync(archive, ct);

            long total = 0;

            foreach (StagedMember member in staged)
            {
                if (member.StagedPath is null)
                {
                    Directory.CreateDirectory(member.Destination);
                    continue;
                }

                Directory.CreateDirectory(Path.GetDirectoryName(member.Destination)!);
                committed.Add(MoveIntoPlace(member));
                total += member.Size;
            }

            complete = true;
            return new AirDropTransferResult(committed, total);
        }
        finally
        {
            // A commit that failed part-way takes back what it had already placed. Only
            // files this upload moved in are named here, never one that was there before.
            if (!complete)
            {
                foreach (string path in committed)
                    TryDelete(() => File.Delete(path), path);
            }

            if (Directory.Exists(staging))
                TryDelete(() => Directory.Delete(staging, recursive: true), staging);
        }
    }

    /// <summary>
    /// Moves a staged member to its destination, or beside it under the first free name.
    ///
    /// Two members can name the same file: iOS names every edited photo
    /// FullSizeRender.heic. Overwriting would hand over one file where the user accepted
    /// three, and say nothing about it. The move itself never overwrites either, so a name
    /// taken between the check and the move, by another transfer finishing at the same
    /// moment, fails the move and the next free name is tried.
    /// </summary>
    private string MoveIntoPlace(StagedMember member)
    {
        for (int attempt = 0; ; attempt++)
        {
            string free = Unused(member.Destination);

            try
            {
                File.Move(member.StagedPath!, free, overwrite: false);
            }
            catch (IOException) when (attempt < 16 && File.Exists(free))
            {
                continue;
            }

            if (free != member.Destination)
            {
                options.Log?.Invoke(
                    $"member {PeerText.Printable(member.Name)} saved as {PeerText.Printable(Path.GetFileName(free))}; that name was taken");
            }

            return free;
        }
    }

    private static void CreateStagingDirectory(string path)
    {
        DirectoryInfo directory = Directory.CreateDirectory(path);

        // The leading dot hides it on Linux; Windows needs the attribute. It is not a place
        // a person should come across half a photo.
        if (OperatingSystem.IsWindows())
            directory.Attributes |= FileAttributes.Hidden;
    }

    /// <summary>Cleanup that must not replace the exception already on its way out.</summary>
    private void TryDelete(Action delete, string path)
    {
        try
        {
            delete();
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            options.Log?.Invoke($"could not remove {PeerText.Printable(path)}: {PeerText.Printable(ex.Message)}");
        }
    }

    /// <summary>
    /// True for a member that names the archive root: ".", "./", "./.", and the like. An
    /// absolute "/" is not the root in this sense. It is an absolute path, and it is left
    /// for ResolveSafePath to refuse.
    /// </summary>
    internal static bool IsArchiveRoot(string name)
    {
        string relative = name.Replace('\\', '/');
        if (relative.StartsWith('/')) return false;

        while (relative.StartsWith("./", StringComparison.Ordinal))
            relative = relative[2..];

        return relative.TrimEnd('/') is "" or ".";
    }

    private static string DescribeBody(HttpHeaders headers) =>
        headers.IsChunked ? "chunked"
        : headers.ContentLength is { } length ? $"{length:N0} bytes"
        : "no body";

    /// <summary>Was this member among the files the user accepted?</summary>
    private static bool IsConsented(AirDropAskRequest request, string memberName)
    {
        string normalised = memberName.Replace('\\', '/');

        return request.Files.Any(file =>
            string.Equals(file.FileBomPath, normalised, StringComparison.Ordinal)
            || string.Equals(file.FileName, Path.GetFileName(normalised), StringComparison.Ordinal));
    }

    /// <summary>
    /// The given path, or the first free "name (n).ext" beside it, so a second member of
    /// the same name cannot replace the first.
    /// </summary>
    private static string Unused(string path)
    {
        if (!File.Exists(path)) return path;

        string directory = Path.GetDirectoryName(path)!;
        string name = Path.GetFileNameWithoutExtension(path);
        string extension = Path.GetExtension(path);

        for (int n = 2; n < 10_000; n++)
        {
            string candidate = Path.Combine(directory, $"{name} ({n}){extension}");
            if (!File.Exists(candidate)) return candidate;
        }

        throw new AirDropHttpException($"Too many members named like '{Path.GetFileName(path)}'.");
    }

    /// <summary>
    /// Maps an archive member name onto a path inside the download directory, refusing
    /// anything that would escape it.
    ///
    /// The member names come from an unauthenticated peer, so this is the boundary that
    /// stops a transfer the user accepted for "photo.jpg" from also dropping a file into
    /// their startup folder. Checking for ".." by string match is not sufficient — the
    /// only reliable test is to resolve the full path and confirm it is still under the
    /// root.
    /// </summary>
    internal static string ResolveSafePath(string root, string entryName)
    {
        // The rest of this keeps a name inside the download directory; SafeName keeps it from
        // lying once it is there. Applied before the containment checks, so they judge the
        // name that will actually be used.
        if (string.IsNullOrWhiteSpace(entryName))
            throw new AirDropHttpException("Archive member has an empty name.");

        if (entryName.Contains('\0'))
            throw new AirDropHttpException("Archive member name contains a NUL.");

        string relative = SafeName(entryName.Replace('\\', '/'));

        while (relative.StartsWith("./", StringComparison.Ordinal))
            relative = relative[2..];

        if (relative.Length == 0)
            throw new AirDropHttpException("Archive member resolves to the root directory.");

        if (Path.IsPathRooted(relative) || relative.StartsWith('/'))
            throw new AirDropHttpException($"Archive member '{entryName}' is an absolute path.");

        // A Windows drive-relative name like "C:evil" is not caught by IsPathRooted.
        if (relative.Length >= 2 && relative[1] == ':')
            throw new AirDropHttpException($"Archive member '{entryName}' names a drive.");

        string rootFull = Path.TrimEndingDirectorySeparator(Path.GetFullPath(root));
        string candidate = Path.GetFullPath(Path.Combine(rootFull, relative));

        if (!candidate.StartsWith(rootFull + Path.DirectorySeparatorChar, StringComparison.OrdinalIgnoreCase)
            && !string.Equals(candidate, rootFull, StringComparison.OrdinalIgnoreCase))
        {
            throw new AirDropHttpException($"Archive member '{entryName}' escapes the download directory.");
        }

        if (string.Equals(candidate, rootFull, StringComparison.OrdinalIgnoreCase))
            throw new AirDropHttpException($"Archive member '{entryName}' resolves to the download directory itself.");

        return candidate;
    }

    /// <summary>
    /// A member name with every control and direction-formatting character replaced by '_'.
    ///
    /// The danger outlives the transfer. A file saved as "photo", U+202E, "gpj.exe" is shown by
    /// Explorer, and by most file managers, as "photoexe.jpg": a program posing as a photo,
    /// waiting for whoever opens the folder later. Consent cannot be relied on to catch it,
    /// because the archive may hold members the /Ask never listed. On Linux, where the CLI
    /// runs over OWL, control characters are legal in names too, and an escape sequence in a
    /// file name reaches any terminal that lists the directory.
    ///
    /// Replaced rather than refused. Refusing would fail a whole share over a character a
    /// legitimate name can carry: Hebrew and Arabic file names sometimes hold an invisible
    /// right-to-left mark. Replacing costs that sender one visible underscore, and costs a
    /// disguise everything, since the true extension is then the one on show. '_' rather than
    /// the '?' used on screen, because Windows forbids '?' in a file name. The characters are
    /// the ones <see cref="PeerText.Printable"/> replaces, so the name shown and the name saved
    /// are judged the same way.
    /// </summary>
    internal static string SafeName(string name) =>
        name.Any(PeerText.IsUnsafe) ? new string(name.Select(c => PeerText.IsUnsafe(c) ? '_' : c).ToArray()) : name;

    private static async Task RespondPlistAsync(
        HttpConnection connection,
        int status,
        string reason,
        Dictionary<string, object?> payload,
        CancellationToken ct)
    {
        var headers = new HttpHeaders();
        headers.Set("Content-Type", "application/octet-stream");

        await connection.WriteResponseAsync(status, reason, headers, BinaryPlistWriter.Write(payload), ct);
    }
}

/// <summary>
/// Caps how many bytes a peer can push before we give up on the transfer. Used twice on an
/// upload: on the body as sent, and on what it decompresses to.
/// </summary>
internal sealed class LimitedStream(Stream inner, long limit, string what = "Upload") : Stream
{
    private long _read;

    public override async ValueTask<int> ReadAsync(Memory<byte> buffer, CancellationToken ct = default)
    {
        int read = await inner.ReadAsync(buffer, ct);
        _read += read;

        if (_read > limit)
            throw new AirDropHttpException($"{what} exceeded the {limit} byte limit.");

        return read;
    }

    public override int Read(byte[] buffer, int offset, int count) =>
        ReadAsync(buffer.AsMemory(offset, count)).AsTask().GetAwaiter().GetResult();

    public override bool CanRead => true;
    public override bool CanSeek => false;
    public override bool CanWrite => false;
    public override long Length => throw new NotSupportedException();
    public override long Position { get => _read; set => throw new NotSupportedException(); }
    public override void Flush() { }
    public override long Seek(long offset, SeekOrigin origin) => throw new NotSupportedException();
    public override void SetLength(long value) => throw new NotSupportedException();
    public override void Write(byte[] buffer, int offset, int count) => throw new NotSupportedException();
}

/// <summary>
/// Replays a handful of bytes already read from a stream, then continues with the rest.
/// Needed because identifying the upload encoding means consuming its first bytes, and
/// the decompressor still has to see them.
/// </summary>
internal sealed class PrefixedStream(ReadOnlyMemory<byte> prefix, Stream rest) : Stream
{
    private int _offset;

    public override async ValueTask<int> ReadAsync(Memory<byte> buffer, CancellationToken ct = default)
    {
        if (_offset < prefix.Length)
        {
            int take = Math.Min(buffer.Length, prefix.Length - _offset);
            prefix.Slice(_offset, take).CopyTo(buffer);
            _offset += take;
            return take;
        }

        return await rest.ReadAsync(buffer, ct);
    }

    public override int Read(byte[] buffer, int offset, int count) =>
        ReadAsync(buffer.AsMemory(offset, count)).AsTask().GetAwaiter().GetResult();

    public override bool CanRead => true;
    public override bool CanSeek => false;
    public override bool CanWrite => false;
    public override long Length => throw new NotSupportedException();
    public override long Position { get => throw new NotSupportedException(); set => throw new NotSupportedException(); }
    public override void Flush() { }
    public override long Seek(long offset, SeekOrigin origin) => throw new NotSupportedException();
    public override void SetLength(long value) => throw new NotSupportedException();
    public override void Write(byte[] buffer, int offset, int count) => throw new NotSupportedException();
}
