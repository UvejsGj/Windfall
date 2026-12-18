using System.Buffers.Binary;
using System.Diagnostics;
using System.IO.Compression;
using System.Net;
using System.Net.Sockets;
using System.Security.Cryptography.X509Certificates;
using System.Text;
using Windfall.Protocol;
using Windfall.Protocol.Archive;
using Windfall.Protocol.Compression;
using Windfall.Protocol.Discovery;
using Windfall.Protocol.Http;
using Windfall.Protocol.Plist;
using Windfall.Protocol.Tls;
using Xunit;

namespace Windfall.Protocol.Tests;

/// <summary>
/// The whole stack over a real socket: TLS, our HTTP, bplist bodies, cpio, DVZip. Our
/// sender talking to our receiver cannot prove Apple compatibility — only a real device
/// can do that — but it does prove the layers compose, which is the thing that has to
/// be true before a real device is worth the trouble.
/// </summary>
public class AirDropFlowTests : IDisposable
{
    private readonly string _downloadDir =
        Path.Combine(Path.GetTempPath(), $"windfall-flow-{Guid.NewGuid():N}");

    public void Dispose()
    {
        try { Directory.Delete(_downloadDir, recursive: true); } catch { /* best effort */ }
        GC.SuppressFinalize(this);
    }

    /// <summary>
    /// <see cref="Client"/> is the sender's TLS stream, for tests that must send what our own
    /// sender never would. Such a test drives it directly and leaves <see cref="Session"/> unused.
    /// </summary>
    private sealed record Harness(
        Task<AirDropTransferResult?> ServerTask,
        AirDropSenderSession Session,
        Stream Client,
        Func<Task> Shutdown);

    private async Task<Harness> StartAsync(
        Func<AirDropAskRequest, CancellationToken, Task<bool>> consent,
        AirDropReceiverFlags flags = AirDropReceiverFlags.SupportsDvZip,
        Action<string>? log = null,
        bool earlyAsk = false,
        long maxExtractedBytes = AirDropReceiverOptions.DefaultMaxExtractedBytes,
        TimeSpan? closingChunkGrace = null)
    {
        var receiver = new AirDropReceiver(new AirDropReceiverOptions
        {
            DownloadDirectory = _downloadDir,
            ConsentHandler = consent,
            Flags = flags,
            Log = log,
            EarlyAskReply = earlyAsk,
            MaxExtractedBytes = maxExtractedBytes,
            ClosingChunkGrace = closingChunkGrace ?? TimeSpan.FromSeconds(5),
        });

        X509Certificate2 serverCert = AirDropCertificate.CreateSelfSigned("Windfall-Receiver");
        X509Certificate2 clientCert = AirDropCertificate.CreateSelfSigned("Windfall-Sender");

        var listener = new TcpListener(IPAddress.Loopback, 0);
        listener.Start();
        int port = ((IPEndPoint)listener.LocalEndpoint).Port;

        var serverTask = Task.Run(async () =>
        {
            using TcpClient accepted = await listener.AcceptTcpClientAsync();
            await using var ssl = await AirDropTls.AuthenticateAsServerAsync(accepted.GetStream(), serverCert);
            return await receiver.HandleConnectionAsync(ssl);
        });

        var tcp = new TcpClient();
        await tcp.ConnectAsync(IPAddress.Loopback, port);
        var clientSsl = await AirDropTls.AuthenticateAsClientAsync(tcp.GetStream(), clientCert);

        var session = new AirDropSenderSession(clientSsl, flags);

        return new Harness(serverTask, session, clientSsl, async () =>
        {
            await session.DisposeAsync();
            await clientSsl.DisposeAsync();
            tcp.Dispose();
            listener.Stop();
            serverCert.Dispose();
            clientCert.Dispose();
        });
    }

    private static string WriteTempFile(string name, string content)
    {
        string dir = Path.Combine(Path.GetTempPath(), $"windfall-src-{Guid.NewGuid():N}");
        Directory.CreateDirectory(dir);

        string path = Path.Combine(dir, name);
        File.WriteAllText(path, content);
        return path;
    }

    [Fact]
    public async Task Full_flow_transfers_files_when_consent_is_given()
    {
        AirDropAskRequest? seen = null;

        Harness h = await StartAsync((request, _) =>
        {
            seen = request;
            return Task.FromResult(true);
        });

        try
        {
            AirDropReceiverIdentity? identity = await h.Session.DiscoverAsync();
            Assert.Equal("Windfall", identity!.ComputerName);

            var files = new[]
            {
                AirDropOutgoingFile.FromPath(WriteTempFile("photo.jpg", new string('p', 5001))),
                AirDropOutgoingFile.FromPath(WriteTempFile("notes.txt", "hello from the sender")),
            };

            bool accepted = await h.Session.AskAsync(new AirDropAskRequest(
                "Sender PC", "Windows", Guid.NewGuid().ToString(),
                AirDropAskRequest.FinderBundleId,
                files.Select(f => f.ToEntry()).ToList()));

            Assert.True(accepted);
            await h.Session.UploadAsync(files);
        }
        finally
        {
            await h.Shutdown();
        }

        AirDropTransferResult? result = await h.ServerTask.WaitAsync(TimeSpan.FromSeconds(30));

        Assert.NotNull(result);
        Assert.Equal(2, result.Files.Count);

        // The metadata the user consented to must describe the bytes that arrived.
        Assert.Equal("Sender PC", seen!.SenderComputerName);
        Assert.Equal(["photo.jpg", "notes.txt"], seen.Files.Select(f => f.FileName));

        Assert.Equal(new string('p', 5001), await File.ReadAllTextAsync(Path.Combine(_downloadDir, "photo.jpg")));
        Assert.Equal("hello from the sender", await File.ReadAllTextAsync(Path.Combine(_downloadDir, "notes.txt")));
    }

    [Fact]
    public async Task Declining_consent_blocks_the_upload()
    {
        Harness h = await StartAsync((_, _) => Task.FromResult(false));

        try
        {
            var file = AirDropOutgoingFile.FromPath(WriteTempFile("unwanted.txt", "should never land"));

            bool accepted = await h.Session.AskAsync(new AirDropAskRequest(
                "Sender PC", "Windows", "id", AirDropAskRequest.FinderBundleId, [file.ToEntry()]));

            Assert.False(accepted);

            // The sender refuses locally as well, so a bug in one side is not enough.
            await Assert.ThrowsAsync<InvalidOperationException>(() => h.Session.UploadAsync([file]));
        }
        finally
        {
            await h.Shutdown();
        }

        await h.ServerTask.WaitAsync(TimeSpan.FromSeconds(30));
        Assert.False(Directory.Exists(_downloadDir) && Directory.GetFiles(_downloadDir).Length > 0);
    }

    [Fact]
    public async Task The_preview_reaches_the_consent_prompt_intact()
    {
        // The receiver has to show the preview before the user answers, so it must be
        // fully available inside the consent callback — not something fetched later.
        byte[] icon = new byte[70_000];
        Random.Shared.NextBytes(icon);

        byte[]? seen = null;

        Harness h = await StartAsync((request, _) =>
        {
            seen = request.FileIcon;
            return Task.FromResult(false);
        });

        try
        {
            var file = AirDropOutgoingFile.FromPath(WriteTempFile("photo.jpg", "pixels"));

            await h.Session.AskAsync(new AirDropAskRequest(
                "Sender PC", "Windows", "id", AirDropAskRequest.FinderBundleId, [file.ToEntry()],
                FileIcon: icon));
        }
        finally
        {
            await h.Shutdown();
        }

        await h.ServerTask.WaitAsync(TimeSpan.FromSeconds(30));
        Assert.Equal(icon, seen);
    }

    [Theory]
    [InlineData(AirDropReceiverFlags.SupportsDvZip, "upload: dvzip, first bytes ")]
    [InlineData(AirDropReceiverFlags.None, "upload: gzip, first bytes 1F8B")]
    public async Task The_receiver_reports_which_encoding_arrived(AirDropReceiverFlags flags, string expected)
    {
        var log = new List<string>();
        Harness h = await StartAsync((_, _) => Task.FromResult(true), flags, log.Add);

        try
        {
            var file = AirDropOutgoingFile.FromPath(WriteTempFile("logged.txt", "which encoding?"));

            Assert.True(await h.Session.AskAsync(new AirDropAskRequest(
                "Sender PC", "Windows", "id", AirDropAskRequest.FinderBundleId, [file.ToEntry()])));

            await h.Session.UploadAsync([file]);
        }
        finally
        {
            await h.Shutdown();
        }

        await h.ServerTask.WaitAsync(TimeSpan.FromSeconds(30));

        Assert.Contains(log, line => line.StartsWith(expected, StringComparison.Ordinal));
        Assert.Contains("member ./logged.txt (15 bytes)", log);
    }

    [Fact]
    public async Task Early_ask_reply_still_completes_a_transfer_when_the_sender_ignores_it()
    {
        // A sender that writes its whole /Ask body before reading the response — ours, and
        // the case where iOS does not honour the early reply — must still transfer. This is
        // the safety net under the experiment: switching it on cannot break a real send.
        var log = new List<string>();
        Harness h = await StartAsync((_, _) => Task.FromResult(true), log: log.Add, earlyAsk: true);

        try
        {
            var file = AirDropOutgoingFile.FromPath(WriteTempFile("early.txt", "sent under early-ask"));

            Assert.True(await h.Session.AskAsync(new AirDropAskRequest(
                "Sender PC", "Windows", "id", AirDropAskRequest.FinderBundleId, [file.ToEntry()])));

            await h.Session.UploadAsync([file]);
        }
        finally
        {
            await h.Shutdown();
        }

        await h.ServerTask.WaitAsync(TimeSpan.FromSeconds(30));

        Assert.Contains(log, line => line.StartsWith("early-ask: answering 200 before", StringComparison.Ordinal));
        Assert.Contains(log, line => line.StartsWith("early-ask: body of ", StringComparison.Ordinal));
        Assert.Equal("sent under early-ask", await File.ReadAllTextAsync(Path.Combine(_downloadDir, "early.txt")));
    }

    [Fact]
    public async Task Early_ask_writes_nothing_when_the_prompt_is_declined()
    {
        // Early-ask answers /Ask before anyone has been asked, so the boundary moves to the
        // disk: the bytes arrive, the person says no, and nothing may be left behind. This
        // is the test that keeps the answer-first trick from becoming an open door.
        var log = new List<string>();
        Harness h = await StartAsync((_, _) => Task.FromResult(false), log: log.Add, earlyAsk: true);

        try
        {
            var file = AirDropOutgoingFile.FromPath(WriteTempFile("refused.txt", "must not land"));

            // /Ask still reports success: that answer went out before the decision existed.
            Assert.True(await h.Session.AskAsync(new AirDropAskRequest(
                "Sender PC", "Windows", "id", AirDropAskRequest.FinderBundleId, [file.ToEntry()])));

            // The refusal reaches the sender at /Upload instead: as the 401, or as the close
            // that follows it, whichever the sender meets first while it is still writing.
            Exception? refusal = await Record.ExceptionAsync(() => h.Session.UploadAsync([file]));
            Assert.True(refusal is AirDropHttpException or IOException, $"Expected a refusal, got {refusal?.GetType().Name ?? "success"}.");
        }
        finally
        {
            await h.Shutdown();
        }

        AirDropTransferResult? result = await h.ServerTask.WaitAsync(TimeSpan.FromSeconds(30));

        Assert.Null(result);
        Assert.False(File.Exists(Path.Combine(_downloadDir, "refused.txt")));
        Assert.Contains("declined: the upload is refused unread", log);
        Assert.DoesNotContain(log, line => line.StartsWith("upload: ", StringComparison.Ordinal));
    }

    [Fact]
    public async Task Early_ask_reads_none_of_the_upload_until_consent_is_given()
    {
        // The property that makes early-ask safe as a default. Reading the upload while the
        // prompt is open would let any stranger make us inflate an archive into memory
        // before anyone agreed, once per parallel connection. The upload's sniff line is the
        // first thing that reads its body, so it must come after the decision, never before.
        var log = new List<string>();
        void Add(string line) { lock (log) log.Add(line); }

        Harness h = await StartAsync(async (_, ct) =>
        {
            // Long enough for the upload to be sitting unread by the time this returns.
            await Task.Delay(500, ct);
            Add("consent given");
            return true;
        }, log: Add, earlyAsk: true);

        try
        {
            var file = AirDropOutgoingFile.FromPath(WriteTempFile("waited.txt", "read only after yes"));

            Assert.True(await h.Session.AskAsync(new AirDropAskRequest(
                "Sender PC", "Windows", "id", AirDropAskRequest.FinderBundleId, [file.ToEntry()])));

            await h.Session.UploadAsync([file]);
        }
        finally
        {
            await h.Shutdown();
        }

        await h.ServerTask.WaitAsync(TimeSpan.FromSeconds(30));

        List<string> seen;
        lock (log) seen = [.. log];

        int consent = seen.IndexOf("consent given");
        int firstRead = seen.FindIndex(line => line.StartsWith("upload: ", StringComparison.Ordinal));

        Assert.True(consent >= 0, "the consent handler never ran");
        Assert.True(firstRead > consent, $"the upload was read before consent: {string.Join(" | ", seen)}");
        Assert.Equal("read only after yes", await File.ReadAllTextAsync(Path.Combine(_downloadDir, "waited.txt")));
    }

    [Fact]
    public void Early_ask_is_on_by_default()
    {
        // Pinned because it is a decision, not an accident: without it every iPhone share
        // over this AWDL link came back "Declined" (sessions 6 and 7).
        var options = new AirDropReceiverOptions
        {
            DownloadDirectory = _downloadDir,
            ConsentHandler = (_, _) => Task.FromResult(false),
        };

        Assert.True(options.EarlyAskReply);
    }

    [Fact]
    public async Task Each_request_and_its_answer_is_logged_as_it_happens()
    {
        var log = new List<string>();
        Harness h = await StartAsync((_, _) => Task.FromResult(true), log: log.Add);

        try
        {
            await h.Session.DiscoverAsync();

            var file = AirDropOutgoingFile.FromPath(WriteTempFile("traced.txt", "trace me"));

            Assert.True(await h.Session.AskAsync(new AirDropAskRequest(
                "Sender PC", "Windows", "id", AirDropAskRequest.FinderBundleId, [file.ToEntry()])));

            await h.Session.UploadAsync([file]);
        }
        finally
        {
            await h.Shutdown();
        }

        await h.ServerTask.WaitAsync(TimeSpan.FromSeconds(30));

        Assert.Contains(log, line => line.StartsWith("request POST /Discover (", StringComparison.Ordinal));
        Assert.Contains(log, line => line.StartsWith("request POST /Ask (", StringComparison.Ordinal) && line.EndsWith(" bytes)"));
        Assert.Contains(log, line => line.StartsWith("/Ask body: ", StringComparison.Ordinal));
        Assert.Contains(log, line => line.StartsWith("-> 200 accepted (body ", StringComparison.Ordinal));
        Assert.Contains("request POST /Upload (chunked)", log);
        Assert.Contains("upload complete: 1 file(s), 8 bytes -> 200", log);
        Assert.Equal("connection closed after the upload", log[^1]);
    }

    [Fact]
    public async Task A_second_upload_meets_a_closed_connection()
    {
        // One /Upload per connection: the receiver closes once it has answered. An iPhone
        // sends a share of several items as one archive, so nothing it sends is lost by this.
        var log = new List<string>();
        Harness h = await StartAsync((_, _) => Task.FromResult(true), log: log.Add);

        try
        {
            var first = AirDropOutgoingFile.FromPath(WriteTempFile("first.txt", "one"));
            var second = AirDropOutgoingFile.FromPath(WriteTempFile("second.txt", "two"));

            Assert.True(await h.Session.AskAsync(new AirDropAskRequest(
                "Sender PC", "Windows", "id", AirDropAskRequest.FinderBundleId,
                [first.ToEntry(), second.ToEntry()])));

            await h.Session.UploadAsync([first]);

            // Our sender meets the close either writing the request or reading its answer.
            Exception? refusal = await Record.ExceptionAsync(() => h.Session.UploadAsync([second]));
            Assert.True(refusal is AirDropHttpException or IOException, $"Expected a closed connection, got {refusal?.GetType().Name ?? "success"}.");
        }
        finally
        {
            await h.Shutdown();
        }

        await h.ServerTask.WaitAsync(TimeSpan.FromSeconds(30));

        Assert.Equal("connection closed after the upload", log[^1]);
        Assert.Equal(1, log.Count(line => line.StartsWith("request POST /Upload", StringComparison.Ordinal)));
        Assert.False(File.Exists(Path.Combine(_downloadDir, "second.txt")));
    }

    [Fact]
    public async Task Over_TLS_an_upload_without_its_closing_chunk_is_answered_and_the_connection_closed()
    {
        // The same as the scripted case, over a real socket and TLS, where the read left
        // waiting for the closing chunk is a real one and the 200 is written beside it.
        var log = new List<string>();
        void Add(string line) { lock (log) log.Add(line); }

        Harness h = await StartAsync((_, _) => Task.FromResult(true), log: Add,
            closingChunkGrace: TimeSpan.FromMilliseconds(300));

        byte[] content = Encoding.UTF8.GetBytes("arrived without its closing chunk");

        var archive = new MemoryStream();
        var writer = new CpioWriter(archive);
        await writer.WriteDirectoryAsync(".");
        await writer.WriteFileAsync("./quiet.txt", content);
        await writer.CompleteAsync();

        var body = new MemoryStream();
        await DvZip.CompressAsync(new MemoryStream(archive.ToArray()), body);

        try
        {
            await using var http = new HttpConnection(h.Client, ownsStream: false);

            var ask = new AirDropAskRequest("Sender PC", "Windows", "id", AirDropAskRequest.FinderBundleId,
                [AirDropFileEntry.ForFile("quiet.txt")]);

            var askHeaders = new HttpHeaders();
            askHeaders.Set("Content-Type", "application/octet-stream");
            await http.WriteRequestAsync("POST", "/Ask", askHeaders, BinaryPlistWriter.Write(ask.ToPlist()));

            HttpResponseHead answer = await http.ReadResponseHeadAsync();
            await http.ReadBodyAsync(answer.Headers, 1024 * 1024);
            Assert.True(answer.IsSuccess);

            // The upload's head and its one chunk, written by hand: our own writer always
            // ends a body properly.
            await h.Client.WriteAsync(Encoding.ASCII.GetBytes(
                $"POST /Upload HTTP/1.1\r\nContent-Type: application/x-cpio\r\nTransfer-Encoding: chunked\r\n\r\n{body.Length:X}\r\n"));
            await h.Client.WriteAsync(body.ToArray());
            await h.Client.WriteAsync("\r\n"u8.ToArray());
            await h.Client.FlushAsync();

            using var deadline = new CancellationTokenSource(TimeSpan.FromSeconds(20));

            HttpResponseHead uploaded = await http.ReadResponseHeadAsync(deadline.Token);
            Assert.Equal(200, uploaded.StatusCode);
            Assert.Equal("close", uploaded.Headers["Connection"]);

            // Then the receiver's end of the connection closes.
            Exception? end = await Record.ExceptionAsync(() => http.ReadResponseHeadAsync(deadline.Token));
            Assert.True(end is AirDropHttpException or IOException, $"Expected the connection to close, got {end?.GetType().Name ?? "another response"}.");
        }
        finally
        {
            await h.Shutdown();
        }

        AirDropTransferResult? result = await h.ServerTask.WaitAsync(TimeSpan.FromSeconds(30));

        Assert.NotNull(result);
        Assert.Equal(content, await File.ReadAllBytesAsync(Path.Combine(_downloadDir, "quiet.txt")));

        lock (log)
            Assert.Contains(log, line => line.StartsWith("upload complete (no closing chunk): 1 file(s)", StringComparison.Ordinal));
    }

    [Fact]
    public async Task Upload_without_a_preceding_ask_is_refused_by_the_receiver()
    {
        // The property that makes consent meaningful. Driven with a raw connection so
        // the sender's own guard cannot mask a missing check on the receiving side.
        var receiver = new AirDropReceiver(new AirDropReceiverOptions
        {
            DownloadDirectory = _downloadDir,
            ConsentHandler = (_, _) => Task.FromResult(true),
        });

        using X509Certificate2 serverCert = AirDropCertificate.CreateSelfSigned("Windfall-Receiver");
        using X509Certificate2 clientCert = AirDropCertificate.CreateSelfSigned("Windfall-Sender");

        var listener = new TcpListener(IPAddress.Loopback, 0);
        listener.Start();
        int port = ((IPEndPoint)listener.LocalEndpoint).Port;

        var serverTask = Task.Run(async () =>
        {
            using TcpClient accepted = await listener.AcceptTcpClientAsync();
            await using var ssl = await AirDropTls.AuthenticateAsServerAsync(accepted.GetStream(), serverCert);
            return await receiver.HandleConnectionAsync(ssl);
        });

        try
        {
            using var tcp = new TcpClient();
            await tcp.ConnectAsync(IPAddress.Loopback, port);

            await using var ssl = await AirDropTls.AuthenticateAsClientAsync(tcp.GetStream(), clientCert);
            await using var connection = new HttpConnection(ssl, ownsStream: false);

            await connection.WriteRequestAsync("POST", "/Upload", new HttpHeaders(), "not-an-archive"u8.ToArray());

            HttpResponseHead response = await connection.ReadResponseHeadAsync();
            await connection.ReadBodyAsync(response.Headers, 4096);

            Assert.Equal(401, response.StatusCode);
        }
        finally
        {
            listener.Stop();
        }

        AirDropTransferResult? result = await serverTask.WaitAsync(TimeSpan.FromSeconds(30));
        Assert.Null(result);
    }

    [Fact]
    public async Task Gzip_fallback_carries_the_transfer_when_the_peer_lacks_dvzip()
    {
        Harness h = await StartAsync((_, _) => Task.FromResult(true), AirDropReceiverFlags.None);

        try
        {
            Assert.False(h.Session.UsesDvZip);

            var file = AirDropOutgoingFile.FromPath(WriteTempFile("plain.txt", "gzip path"));

            Assert.True(await h.Session.AskAsync(new AirDropAskRequest(
                "Sender PC", "Windows", "id", AirDropAskRequest.FinderBundleId, [file.ToEntry()])));

            await h.Session.UploadAsync([file]);
        }
        finally
        {
            await h.Shutdown();
        }

        await h.ServerTask.WaitAsync(TimeSpan.FromSeconds(30));
        Assert.Equal("gzip path", await File.ReadAllTextAsync(Path.Combine(_downloadDir, "plain.txt")));
    }

    [Fact]
    public async Task A_large_file_streams_through_the_whole_stack()
    {
        Harness h = await StartAsync((_, _) => Task.FromResult(true));

        string source = Path.Combine(Path.GetTempPath(), $"windfall-big-{Guid.NewGuid():N}.bin");
        var payload = new byte[3 * 1024 * 1024 + 7]; // deliberately not block-aligned
        Random.Shared.NextBytes(payload);
        await File.WriteAllBytesAsync(source, payload);

        try
        {
            var file = new AirDropOutgoingFile(source, "big.bin");

            Assert.True(await h.Session.AskAsync(new AirDropAskRequest(
                "Sender PC", "Windows", "id", AirDropAskRequest.FinderBundleId, [file.ToEntry()])));

            await h.Session.UploadAsync([file]);
        }
        finally
        {
            await h.Shutdown();
            File.Delete(source);
        }

        AirDropTransferResult? result = await h.ServerTask.WaitAsync(TimeSpan.FromSeconds(60));

        Assert.Equal(payload.Length, result!.TotalBytes);
        Assert.True(result.BodyBytes > 0);
        Assert.True(result.ReadDuration > TimeSpan.Zero);
        Assert.True(result.ConsentWaitDuringUpload >= TimeSpan.Zero);
        Assert.Equal(payload, await File.ReadAllBytesAsync(Path.Combine(_downloadDir, "big.bin")));
    }

    /// <summary>Everything left in a directory, hidden entries included, since staging is hidden.</summary>
    internal static string[] LeftBehind(string directory) =>
        Directory.Exists(directory)
            ? Directory.GetFileSystemEntries(directory, "*", new EnumerationOptions
            {
                AttributesToSkip = 0,
                RecurseSubdirectories = true,
            })
            : [];

    private static byte[] ZlibBlock(byte[] content)
    {
        using var compressed = new MemoryStream();
        using (var deflate = new ZLibStream(compressed, CompressionLevel.Optimal, leaveOpen: true))
            deflate.Write(content);

        var framed = new byte[4 + compressed.Length];
        BinaryPrimitives.WriteUInt32BigEndian(framed, (uint)compressed.Length);
        compressed.ToArray().CopyTo(framed, 4);
        return framed;
    }

    [Fact]
    public async Task A_DVZip_upload_that_inflates_past_the_cap_fails_and_leaves_nothing()
    {
        // A bomb from a sender the person accepted. The archive is honest, one small file
        // and its trailer, and then a gigabyte of zeros after the trailer: sixty-four DVZip
        // blocks of 16 MiB each, about a megabyte on the wire. No header declares those
        // bytes, so only counting what decompresses can catch them. The receiver this
        // replaced inflated the whole gigabyte into a MemoryStream and then wrote the file.
        const long cap = 4 * 1024 * 1024;
        Harness h = await StartAsync((_, _) => Task.FromResult(true), maxExtractedBytes: cap);

        var archive = new MemoryStream();
        var writer = new CpioWriter(archive);
        await writer.WriteDirectoryAsync(".");
        await writer.WriteFileAsync("./small.bin", new byte[1000]);
        await writer.CompleteAsync();

        var body = new MemoryStream();
        await DvZip.CompressAsync(new MemoryStream(archive.ToArray()), body);

        byte[] zeros = ZlibBlock(new byte[16 * 1024 * 1024]);
        for (int i = 0; i < 64; i++) body.Write(zeros);

        var timer = Stopwatch.StartNew();

        try
        {
            await using var http = new HttpConnection(h.Client, ownsStream: false);

            var ask = new AirDropAskRequest("Sender PC", "Windows", "id", AirDropAskRequest.FinderBundleId,
                [AirDropFileEntry.ForFile("small.bin")]);

            var askHeaders = new HttpHeaders();
            askHeaders.Set("Content-Type", "application/octet-stream");
            await http.WriteRequestAsync("POST", "/Ask", askHeaders, BinaryPlistWriter.Write(ask.ToPlist()));

            HttpResponseHead answer = await http.ReadResponseHeadAsync();
            await http.ReadBodyAsync(answer.Headers, 1024 * 1024);
            Assert.True(answer.IsSuccess);

            var uploadHeaders = new HttpHeaders();
            uploadHeaders.Set("Content-Type", "application/x-cpio");

            try
            {
                await http.WriteStreamingRequestAsync("POST", "/Upload", uploadHeaders,
                    (stream, token) => stream.WriteAsync(body.ToArray(), token).AsTask());
            }
            catch (IOException)
            {
                // The receiver may hang up before the body is all sent, which is the point.
            }
        }
        finally
        {
            await h.Shutdown();
        }

        var failure = await Assert.ThrowsAsync<AirDropHttpException>(
            () => h.ServerTask.WaitAsync(TimeSpan.FromSeconds(30)));

        Assert.Contains("Unpacked upload exceeded", failure.Message);
        Assert.Empty(LeftBehind(_downloadDir));
        Assert.True(timer.Elapsed < TimeSpan.FromSeconds(10), $"Refusing took {timer.Elapsed}; it should stop at the cap.");
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public async Task A_multi_file_share_with_a_folder_arrives_intact(bool earlyAsk)
    {
        // Unpacking now streams each member into staging and moves them into place at the
        // end, so this is the check that it still delivers: several items, one spanning
        // many DVZip blocks, a folder with a file inside, byte for byte, and no staging
        // directory left over. Both consent orders, since early-ask is now the default.
        Harness h = await StartAsync((_, _) => Task.FromResult(true), earlyAsk: earlyAsk);

        string source = Path.Combine(Path.GetTempPath(), $"windfall-share-{Guid.NewGuid():N}");
        string album = Path.Combine(source, "Album");
        Directory.CreateDirectory(album);

        var photo = new byte[300_001]; // incompressible, and not block-aligned
        var inAlbum = new byte[70_001];
        Random.Shared.NextBytes(photo);
        Random.Shared.NextBytes(inAlbum);

        await File.WriteAllBytesAsync(Path.Combine(source, "IMG_0001.HEIC"), photo);
        await File.WriteAllTextAsync(Path.Combine(source, "notes.txt"), "a note");
        await File.WriteAllBytesAsync(Path.Combine(album, "IMG_0002.JPG"), inAlbum);

        AirDropTransferResult? result;

        try
        {
            AirDropOutgoingFile[] files =
            [
                AirDropOutgoingFile.FromPath(Path.Combine(source, "IMG_0001.HEIC")),
                AirDropOutgoingFile.FromPath(Path.Combine(source, "notes.txt")),
                AirDropOutgoingFile.FromPath(album),
            ];

            Assert.True(await h.Session.AskAsync(new AirDropAskRequest(
                "Sender PC", "Windows", "id", AirDropAskRequest.FinderBundleId,
                files.Select(f => f.ToEntry()).ToList())));

            await h.Session.UploadAsync(files);
        }
        finally
        {
            await h.Shutdown();
        }

        try
        {
            result = await h.ServerTask.WaitAsync(TimeSpan.FromSeconds(30));
        }
        finally
        {
            Directory.Delete(source, recursive: true);
        }

        Assert.Equal(3, result!.Files.Count);
        Assert.Equal(photo.Length + "a note".Length + inAlbum.Length, result.TotalBytes);
        Assert.Equal(photo, await File.ReadAllBytesAsync(Path.Combine(_downloadDir, "IMG_0001.HEIC")));
        Assert.Equal("a note", await File.ReadAllTextAsync(Path.Combine(_downloadDir, "notes.txt")));
        Assert.Equal(inAlbum, await File.ReadAllBytesAsync(Path.Combine(_downloadDir, "Album", "IMG_0002.JPG")));
        Assert.DoesNotContain(LeftBehind(_downloadDir), path => path.Contains(".windfall-incoming-"));
    }
}

/// <summary>
/// Archive member names arrive from an unauthenticated peer. These are the names that
/// turn a transfer the user accepted for one file into a write somewhere else entirely.
/// </summary>
public class PathTraversalTests
{
    private static readonly string Root =
        Path.Combine(Path.GetTempPath(), "windfall-root");

    [Theory]
    [InlineData("../escape.txt")]
    [InlineData("../../escape.txt")]
    [InlineData("./../escape.txt")]
    [InlineData("subdir/../../escape.txt")]
    [InlineData("..\\escape.txt")]
    [InlineData("subdir\\..\\..\\escape.txt")]
    [InlineData("/etc/passwd")]
    [InlineData("C:/Windows/System32/evil.dll")]
    [InlineData("C:evil.txt")]
    [InlineData("./")]
    [InlineData(".")]
    [InlineData("")]
    [InlineData("   ")]
    public void Escaping_names_are_refused(string name)
    {
        Assert.Throws<AirDropHttpException>(() => AirDropReceiver.ResolveSafePath(Root, name));
    }

    [Theory]
    [InlineData("./photo‮gpj.exe", "photo_gpj.exe")]
    [InlineData("./dir⁦/x‏.txt", "dir_/x_.txt")]
    [InlineData("../‮", null)]                       // made safe, and still refused for escaping
    [InlineData("‮/../../escape.txt", null)]
    public void Saved_names_are_made_safe_before_containment_is_judged(string name, string? expected)
    {
        if (expected is null)
        {
            Assert.Throws<AirDropHttpException>(() => AirDropReceiver.ResolveSafePath(Root, name));
            return;
        }

        string resolved = AirDropReceiver.ResolveSafePath(Root, name);
        Assert.Equal(expected, Path.GetRelativePath(Root, resolved).Replace('\\', '/'));
    }

    [Theory]
    [InlineData("./photo.jpg", "photo.jpg")]
    [InlineData("photo.jpg", "photo.jpg")]
    [InlineData("./deeper/photo.jpg", "deeper/photo.jpg")]
    [InlineData("./a/b/c/photo.jpg", "a/b/c/photo.jpg")]
    [InlineData("./dots..in..name.txt", "dots..in..name.txt")]
    public void Ordinary_names_resolve_inside_the_root(string name, string expectedRelative)
    {
        string resolved = AirDropReceiver.ResolveSafePath(Root, name);
        string expected = Path.GetFullPath(Path.Combine(Root, expectedRelative.Replace('/', Path.DirectorySeparatorChar)));

        Assert.Equal(expected, resolved);
    }

    [Fact]
    public void A_name_that_merely_contains_dot_dot_is_still_allowed()
    {
        // Rejecting on a substring match for ".." would break legitimate names; the
        // check has to be on the resolved path, not on the text.
        string resolved = AirDropReceiver.ResolveSafePath(Root, "./my..file.txt");
        Assert.StartsWith(Path.GetFullPath(Root), resolved);
    }

    [Fact]
    public void Names_containing_nul_are_refused()
    {
        Assert.Throws<AirDropHttpException>(() => AirDropReceiver.ResolveSafePath(Root, "ok\0evil.txt"));
    }
}

/// <summary>
/// The archive-root member. iOS 26.6 opens its upload archive with a directory named ".",
/// and the first real iPhone transfer died on it. The fix has to let that exact shape
/// through without loosening the traversal guard for anything else.
/// </summary>
public class ArchiveRootTests : IDisposable
{
    private readonly string _root = Path.Combine(Path.GetTempPath(), $"windfall-archive-root-{Guid.NewGuid():N}");

    public void Dispose()
    {
        try { Directory.Delete(_root, recursive: true); } catch { /* best effort */ }
        GC.SuppressFinalize(this);
    }

    private AirDropReceiver Receiver(List<string>? log = null) => new(new AirDropReceiverOptions
    {
        DownloadDirectory = _root,
        ConsentHandler = (_, _) => Task.FromResult(true),
        Log = log is null ? null : new Action<string>(log.Add),
    });

    private static async Task<MemoryStream> ArchiveAsync(Func<CpioWriter, Task> build)
    {
        var output = new MemoryStream();
        var writer = new CpioWriter(output);
        await build(writer);
        await writer.CompleteAsync();
        output.Position = 0;
        return output;
    }

    [Theory]
    [InlineData(".")]
    [InlineData("./")]
    [InlineData("./.")]
    public async Task A_root_directory_member_is_skipped_and_the_file_after_it_extracted(string rootName)
    {
        MemoryStream archive = await ArchiveAsync(async writer =>
        {
            await writer.WriteDirectoryAsync(rootName);
            await writer.WriteFileAsync("./IMG_2350.JPG", "jpeg bytes"u8.ToArray());
        });

        AirDropTransferResult result = await Receiver().ExtractAsync(archive, null, default);

        string expected = Path.Combine(_root, "IMG_2350.JPG");
        Assert.Equal(expected, Assert.Single(result.Files));
        Assert.Equal("jpeg bytes", await File.ReadAllTextAsync(expected));
    }

    [Fact]
    public async Task A_file_claiming_to_be_the_root_is_still_refused()
    {
        MemoryStream archive = await ArchiveAsync(writer => writer.WriteFileAsync(".", "not a directory"u8.ToArray()));

        await Assert.ThrowsAsync<AirDropHttpException>(() => Receiver().ExtractAsync(archive, null, default));
    }

    [Theory]
    [InlineData("..")]
    [InlineData("./..")]
    [InlineData("/")]
    [InlineData("../elsewhere")]
    public async Task Escaping_directory_members_are_still_refused(string name)
    {
        MemoryStream archive = await ArchiveAsync(writer => writer.WriteDirectoryAsync(name));

        await Assert.ThrowsAsync<AirDropHttpException>(() => Receiver().ExtractAsync(archive, null, default));
    }

    [Theory]
    [InlineData(".", true)]
    [InlineData("./", true)]
    [InlineData("./.", true)]
    [InlineData(".\\", true)]
    [InlineData("", true)]
    [InlineData("/", false)]
    [InlineData("..", false)]
    [InlineData("./photo.jpg", false)]
    [InlineData(".hidden", false)]
    public void Archive_root_detection(string name, bool isRoot)
    {
        Assert.Equal(isRoot, AirDropReceiver.IsArchiveRoot(name));
    }

    [Fact]
    public void Logged_names_cannot_carry_terminal_escapes()
    {
        Assert.Equal("a?[2Jb.txt", PeerText.Printable("a[2Jb.txt"));
    }

    [Fact]
    public async Task The_name_a_duplicate_is_saved_under_is_logged_clean()
    {
        // The "saved as" line used to print the renamed file raw, though the member name
        // beside it was cleaned. The override no longer reaches the disk at all, so this now
        // also pins that a disguised name and its duplicate both land under the safe name.
        MemoryStream archive = await ArchiveAsync(async writer =>
        {
            await writer.WriteFileAsync("./photo‮gpj.exe", "first"u8.ToArray());
            await writer.WriteFileAsync("./photo‮gpj.exe", "second"u8.ToArray());
        });

        var log = new List<string>();
        await Receiver(log).ExtractAsync(archive, null, default);

        string savedAs = Assert.Single(log, line => line.Contains("saved as"));
        Assert.Contains("saved as photo_gpj (2).exe", savedAs);
        Assert.DoesNotContain('‮', savedAs);
        Assert.Equal("first", await File.ReadAllTextAsync(Path.Combine(_root, "photo_gpj.exe")));
        Assert.Equal("second", await File.ReadAllTextAsync(Path.Combine(_root, "photo_gpj (2).exe")));
    }

    [Fact]
    public async Task A_direction_override_cannot_disguise_a_file_on_disk()
    {
        // "photo", U+202E, "gpj.exe" displays as "photoexe.jpg" in Explorer. Saved with the
        // override replaced, the real extension is the one anyone sees.
        MemoryStream archive = await ArchiveAsync(writer =>
            writer.WriteFileAsync("./photo‮gpj.exe", "not a photo"u8.ToArray()));

        var log = new List<string>();
        AirDropTransferResult result = await Receiver(log).ExtractAsync(archive, null, default);

        Assert.Equal(Path.Combine(_root, "photo_gpj.exe"), Assert.Single(result.Files));
        Assert.Equal("not a photo", await File.ReadAllTextAsync(result.Files[0]));
        Assert.Contains(log, line => line.Contains("is named photo_gpj.exe on disk"));
        Assert.DoesNotContain(AirDropFlowTests.LeftBehind(_root), path => path.Contains('‮'));
    }

    [Fact]
    public async Task A_direction_override_in_a_directory_name_is_replaced_too()
    {
        MemoryStream archive = await ArchiveAsync(async writer =>
        {
            await writer.WriteDirectoryAsync("./Album⁧x");
            await writer.WriteFileAsync("./Album⁧x/IMG_0001.JPG", "jpeg"u8.ToArray());
        });

        AirDropTransferResult result = await Receiver().ExtractAsync(archive, null, default);

        Assert.Equal(Path.Combine(_root, "Album_x", "IMG_0001.JPG"), Assert.Single(result.Files));
        Assert.DoesNotContain(AirDropFlowTests.LeftBehind(_root), path => path.Contains('⁧'));
    }

    [Theory]
    [InlineData("./report‏.pdf", "report_.pdf")]       // a lone right-to-left mark
    [InlineData("./a\u001b[2Jb.txt", "a_[2Jb.txt")]         // an escape sequence, legal on Linux
    [InlineData("./line\rbreak.txt", "line_break.txt")]     // a carriage return
    public async Task Control_and_direction_characters_are_replaced_in_saved_names(string member, string saved)
    {
        MemoryStream archive = await ArchiveAsync(writer => writer.WriteFileAsync(member, "x"u8.ToArray()));

        AirDropTransferResult result = await Receiver().ExtractAsync(archive, null, default);

        Assert.Equal(Path.Combine(_root, saved), Assert.Single(result.Files));
    }

    [Theory]
    [InlineData("./משפחה.png")]
    [InlineData("./صورة العائلة.jpg")]
    [InlineData("./Ålesund café.heic")]
    public async Task Ordinary_names_in_any_script_are_saved_unchanged(string member)
    {
        // Right-to-left letters are text, not formatting. Only the invisible characters that
        // reorder text are replaced, and a name made of real letters keeps every one.
        MemoryStream archive = await ArchiveAsync(writer => writer.WriteFileAsync(member, "x"u8.ToArray()));

        var log = new List<string>();
        AirDropTransferResult result = await Receiver(log).ExtractAsync(archive, null, default);

        Assert.Equal(Path.Combine(_root, member[2..]), Assert.Single(result.Files));
        Assert.DoesNotContain(log, line => line.Contains("on disk"));
    }

    [Fact]
    public async Task A_disguised_name_is_still_matched_against_the_consent_it_was_given()
    {
        // Consent is checked against the names as sent, before they are made safe, so a
        // file listed in /Ask under its real name is not reported as unlisted.
        var consented = new AirDropAskRequest("Phone", "iPhone", "id", AirDropAskRequest.FinderBundleId,
            [AirDropFileEntry.ForFile("photo‮gpj.exe")]);

        MemoryStream archive = await ArchiveAsync(writer =>
            writer.WriteFileAsync("./photo‮gpj.exe", "x"u8.ToArray()));

        var log = new List<string>();
        await Receiver(log).ExtractAsync(archive, consented, default);

        Assert.DoesNotContain(log, line => line.Contains("was not in the accepted /Ask list"));
    }

    [Fact]
    public async Task Members_with_the_same_name_are_all_kept()
    {
        // iOS names every edited photo FullSizeRender.heic, so a share of three can carry
        // three members under one name. Overwriting would deliver one file in silence.
        MemoryStream archive = await ArchiveAsync(async writer =>
        {
            await writer.WriteDirectoryAsync(".");
            await writer.WriteFileAsync("./FullSizeRender.heic", "first"u8.ToArray());
            await writer.WriteFileAsync("./FullSizeRender.heic", "second"u8.ToArray());
            await writer.WriteFileAsync("./FullSizeRender.heic", "third"u8.ToArray());
        });

        var log = new List<string>();
        AirDropTransferResult result = await Receiver(log).ExtractAsync(archive, null, default);

        Assert.Equal(3, result.Files.Count);
        Assert.Equal("first", await File.ReadAllTextAsync(Path.Combine(_root, "FullSizeRender.heic")));
        Assert.Equal("second", await File.ReadAllTextAsync(Path.Combine(_root, "FullSizeRender (2).heic")));
        Assert.Equal("third", await File.ReadAllTextAsync(Path.Combine(_root, "FullSizeRender (3).heic")));
        Assert.Contains(log, line => line.Contains("saved as FullSizeRender (2).heic"));
    }

    [Fact]
    public async Task A_member_outside_the_accepted_list_is_reported_but_still_written()
    {
        // Apple's own archives carry members that are not in the /Ask list, so this is a
        // report rather than a refusal. It is still worth saying out loud.
        var consented = new AirDropAskRequest("Phone", "iPhone", "id", AirDropAskRequest.FinderBundleId,
            [AirDropFileEntry.ForFile("wanted.txt")]);

        MemoryStream archive = await ArchiveAsync(async writer =>
        {
            await writer.WriteDirectoryAsync(".");
            await writer.WriteFileAsync("./wanted.txt", "asked for"u8.ToArray());
            await writer.WriteFileAsync("./extra.txt", "never mentioned"u8.ToArray());
        });

        var log = new List<string>();
        AirDropTransferResult result = await Receiver(log).ExtractAsync(archive, consented, default);

        Assert.Equal(2, result.Files.Count);
        Assert.Contains("member ./extra.txt was not in the accepted /Ask list", log);
        Assert.DoesNotContain(log, line => line.Contains("./wanted.txt was not in"));
    }
}

/// <summary>
/// How the end of a connection is reported. iOS ends connections with a reset, and can hang
/// up between a transfer being saved and its 200 arriving; neither may be misreported.
/// Driven through a scripted stream instead of sockets, so the reset lands exactly where
/// each test needs it.
/// </summary>
public class ConnectionEndTests : IDisposable
{
    private readonly string _root = Path.Combine(Path.GetTempPath(), $"windfall-ends-{Guid.NewGuid():N}");

    public void Dispose()
    {
        try { Directory.Delete(_root, recursive: true); } catch { /* best effort */ }
        GC.SuppressFinalize(this);
    }

    private AirDropReceiver Receiver(List<string> log, TimeSpan? closingChunkGrace = null) => new(new AirDropReceiverOptions
    {
        DownloadDirectory = _root,
        ConsentHandler = (_, _) => Task.FromResult(true),
        Log = log.Add,
        ClosingChunkGrace = closingChunkGrace ?? TimeSpan.FromSeconds(5),
    });

    /// <summary>The bytes a sender would put on the wire, written by our own HTTP client.</summary>
    private static async Task<byte[]> RequestsAsync(Func<HttpConnection, Task> write)
    {
        var wire = new MemoryStream();
        await using (var client = new HttpConnection(wire, ownsStream: false))
            await write(client);

        return wire.ToArray();
    }

    private static HttpHeaders PlistHeaders()
    {
        var headers = new HttpHeaders();
        headers.Set("Content-Type", "application/octet-stream");
        return headers;
    }

    [Fact]
    public async Task A_reset_after_a_completed_request_is_the_peer_leaving_not_a_failure()
    {
        // Every /Discover in sessions 11 and 12 ended like this, and each was printed as a
        // failed connection, indistinguishable from the real failures beside them.
        byte[] requests = await RequestsAsync(client => client.WriteRequestAsync(
            "POST", "/Discover", PlistHeaders(), BinaryPlistWriter.Write(new Dictionary<string, object?>())));

        var log = new List<string>();
        AirDropTransferResult? result = await Receiver(log).HandleConnectionAsync(
            new ScriptedStream(requests, resetAfterInput: true));

        Assert.Null(result);
        Assert.Contains("-> 200", log);
        Assert.Equal("connection reset by peer between requests", log[^1]);
    }

    [Fact]
    public async Task A_reset_in_the_middle_of_a_request_is_still_a_failure()
    {
        // Only a reset between requests is quiet. One that cuts a body short lost something.
        byte[] requests = "POST /Discover HTTP/1.1\r\nContent-Length: 100\r\n\r\nonly part"u8.ToArray();

        await Assert.ThrowsAsync<IOException>(() => new AirDropReceiver(new AirDropReceiverOptions
        {
            DownloadDirectory = _root,
            ConsentHandler = (_, _) => Task.FromResult(true),
        }).HandleConnectionAsync(new ScriptedStream(requests, resetAfterInput: true)));
    }

    [Fact]
    public async Task A_transfer_saved_before_the_peer_hung_up_is_reported_as_saved()
    {
        // The files are moved into place before the 200 is written. A phone that hangs up in
        // that moment used to turn a transfer that arrived into a reported failure.
        byte[] photo = new byte[5000];
        Random.Shared.NextBytes(photo);

        var ask = new AirDropAskRequest("Phone", "iPhone", "id", AirDropAskRequest.FinderBundleId,
            [AirDropFileEntry.ForFile("IMG_0001.JPG")]);

        byte[] requests = await RequestsAsync(async client =>
        {
            await client.WriteRequestAsync("POST", "/Ask", PlistHeaders(), BinaryPlistWriter.Write(ask.ToPlist()));

            var uploadHeaders = new HttpHeaders();
            uploadHeaders.Set("Content-Type", "application/x-cpio");

            await client.WriteStreamingRequestAsync("POST", "/Upload", uploadHeaders, async (body, token) =>
            {
                await using var dvzip = new DvZipWriteStream(body);
                var archive = new CpioWriter(dvzip);
                await archive.WriteDirectoryAsync(".", token);
                await archive.WriteFileAsync("./IMG_0001.JPG", photo, ct: token);
                await archive.CompleteAsync(token);
                await dvzip.CompleteAsync(token);
            });
        });

        var log = new List<string>();

        // The second response is the /Upload's 200; the first answered /Ask.
        AirDropTransferResult? result = await Receiver(log).HandleConnectionAsync(
            new ScriptedStream(requests, resetAfterInput: false, failResponse: 2));

        Assert.NotNull(result);
        Assert.Equal(photo, await File.ReadAllBytesAsync(Path.Combine(_root, "IMG_0001.JPG")));
        Assert.Contains(log, line => line.StartsWith("saved, but the peer was gone before the 200 reached it", StringComparison.Ordinal));
    }

    [Fact]
    public async Task A_declined_upload_is_refused_at_once_without_reading_its_body()
    {
        // The upload used to be drained before the 401, which over AWDL meant minutes of
        // "Sending" on the phone for a file already refused (session 13). It must now be
        // answered as soon as /Upload arrives, with almost all of its body left unread.
        byte[] photo = new byte[1024 * 1024];
        Random.Shared.NextBytes(photo); // incompressible, so the body on the wire is large too

        var ask = new AirDropAskRequest("Phone", "iPhone", "id", AirDropAskRequest.FinderBundleId,
            [AirDropFileEntry.ForFile("IMG_0002.JPG")]);

        byte[] requests = await RequestsAsync(async client =>
        {
            await client.WriteRequestAsync("POST", "/Ask", PlistHeaders(), BinaryPlistWriter.Write(ask.ToPlist()));

            var uploadHeaders = new HttpHeaders();
            uploadHeaders.Set("Content-Type", "application/x-cpio");

            await client.WriteStreamingRequestAsync("POST", "/Upload", uploadHeaders, async (body, token) =>
            {
                await using var dvzip = new DvZipWriteStream(body);
                var archive = new CpioWriter(dvzip);
                await archive.WriteFileAsync("./IMG_0002.JPG", photo, ct: token);
                await archive.CompleteAsync(token);
                await dvzip.CompleteAsync(token);
            });
        });

        var log = new List<string>();
        var stream = new ScriptedStream(requests, resetAfterInput: false);

        AirDropTransferResult? result = await new AirDropReceiver(new AirDropReceiverOptions
        {
            DownloadDirectory = _root,
            ConsentHandler = (_, _) => Task.FromResult(false),
            Log = log.Add,
        }).HandleConnectionAsync(stream);

        Assert.Null(result);
        Assert.Contains(stream.Responses, line => line.StartsWith("HTTP/1.1 401", StringComparison.Ordinal));
        Assert.True(stream.Consumed < requests.Length / 2,
            $"Read {stream.Consumed:N0} of {requests.Length:N0} bytes; a refused upload must not be drained.");
        Assert.Contains("declined: the upload is refused unread", log);
        Assert.DoesNotContain(log, line => line.StartsWith("upload: ", StringComparison.Ordinal));
        Assert.False(File.Exists(Path.Combine(_root, "IMG_0002.JPG")));
    }

    [Fact]
    public async Task An_ask_whose_references_expand_is_refused_like_any_unreadable_ask()
    {
        // The /Ask body is decoded before anyone is asked. A body whose shared references
        // expand must end as an ordinary refusal: nothing consented to, the upload refused
        // unread, and the connection handled to its end rather than taking the receiver down.
        // Unbounded, this body decoded to an /Ask with no files, which --yes then accepted.
        byte[] requests = await RequestsAsync(async client =>
        {
            await client.WriteRequestAsync("POST", "/Ask", PlistHeaders(), BinaryPlistMalformedTests.ChainOfSharedArrays(16));

            var uploadHeaders = new HttpHeaders();
            uploadHeaders.Set("Content-Type", "application/x-cpio");

            await client.WriteStreamingRequestAsync("POST", "/Upload", uploadHeaders, async (body, token) =>
            {
                var archive = new CpioWriter(body);
                await archive.WriteFileAsync("./planted.txt", "not asked for"u8.ToArray(), ct: token);
                await archive.CompleteAsync(token);
            });
        });

        var log = new List<string>();
        var stream = new ScriptedStream(requests, resetAfterInput: false);

        AirDropTransferResult? result = await Receiver(log).HandleConnectionAsync(stream);

        Assert.Null(result);
        Assert.Contains(log, line => line.StartsWith("early-ask: body read ended", StringComparison.Ordinal)
            && line.Contains("Shared references expand", StringComparison.Ordinal));
        Assert.Equal(["HTTP/1.1 200 OK", "HTTP/1.1 401 Unauthorized"], stream.Responses);
        Assert.False(File.Exists(Path.Combine(_root, "planted.txt")));
    }

    /// <summary>A share as an iPhone builds it: the root directory, then one photo.</summary>
    private static async Task<byte[]> PhotoArchiveAsync(byte[] photo, bool trailer = true, byte[]? afterTrailer = null)
    {
        var output = new MemoryStream();
        var writer = new CpioWriter(output);
        await writer.WriteDirectoryAsync(".");
        await writer.WriteFileAsync("./IMG_0003.JPG", photo);
        if (trailer) await writer.CompleteAsync();
        if (afterTrailer is not null) output.Write(afterTrailer);
        return output.ToArray();
    }

    private static async Task<byte[]> DvZipAsync(byte[] archive)
    {
        var body = new MemoryStream();
        await DvZip.CompressAsync(new MemoryStream(archive), body);
        return body.ToArray();
    }

    /// <summary>
    /// An /Ask for the photo, then an /Upload whose chunked body is <paramref name="body"/>,
    /// with or without the closing 0-chunk, and optionally more requests after it.
    /// </summary>
    private static async Task<byte[]> AskAndUploadAsync(byte[] body, bool closingChunk,
        Func<HttpConnection, Task>? then = null, string? totalBytes = null)
    {
        var ask = new AirDropAskRequest("Phone", "iPhone", "id", AirDropAskRequest.FinderBundleId,
            [AirDropFileEntry.ForFile("IMG_0003.JPG")]);

        byte[] requests = await RequestsAsync(async client =>
        {
            await client.WriteRequestAsync("POST", "/Ask", PlistHeaders(), BinaryPlistWriter.Write(ask.ToPlist()));

            var uploadHeaders = new HttpHeaders();
            uploadHeaders.Set("Content-Type", "application/x-cpio");
            if (totalBytes is not null) uploadHeaders.Set("TotalBytes", totalBytes);
            await client.WriteStreamingRequestAsync("POST", "/Upload", uploadHeaders,
                (stream, token) => stream.WriteAsync(body, token).AsTask());
        });

        if (!closingChunk)
        {
            Assert.True(requests.AsSpan().EndsWith("0\r\n\r\n"u8));
            requests = requests[..^5];
        }

        return then is null ? requests : [.. requests, .. await RequestsAsync(then)];
    }

    [Fact]
    public async Task Eof_after_a_complete_counted_dvzip_upload_preserves_the_photo()
    {
        byte[] photo = new byte[200_003];
        Random.Shared.NextBytes(photo);
        byte[] body = await DvZipAsync(await PhotoArchiveAsync(photo));
        byte[] requests = await AskAndUploadAsync(body, false, totalBytes: body.Length.ToString());
        var stream = new ScriptedStream(requests, resetAfterInput: false);
        var log = new List<string>();
        var result = await Receiver(log).HandleConnectionAsync(stream);
        Assert.NotNull(result);
        Assert.Equal(photo, await File.ReadAllBytesAsync(Path.Combine(_root, "IMG_0003.JPG")));
        Assert.Contains(log, line => line.Contains("no closing chunk"));
        Assert.Equal(["HTTP/1.1 200 OK", "HTTP/1.1 200 OK"], stream.Responses);
    }

    [Theory]
    [InlineData("no count")]
    [InlineData("wrong count")]
    [InlineData("no trailer")]
    [InlineData("extra data")]
    [InlineData("partial block header")]
    [InlineData("partial chunk header")]
    [InlineData("raw")]
    public async Task Eof_with_unconfirmed_archive_is_never_committed(string defect)
    {
        var archive = await PhotoArchiveAsync(new byte[5000], trailer: defect != "no trailer",
            afterTrailer: defect == "extra data" ? [42] : null);
        byte[] body = defect == "raw" ? archive : await DvZipAsync(archive);
        if (defect == "partial block header") body = [.. body, 0];
        string? count = defect == "no count" ? null : (body.Length + (defect == "wrong count" ? 1 : 0)).ToString();
        byte[] requests = await AskAndUploadAsync(body, false, totalBytes: count);
        if (defect == "partial chunk header") requests = [.. requests, (byte)'0'];
        var stream = new ScriptedStream(requests, resetAfterInput: false);
        await Assert.ThrowsAsync<AirDropHttpException>(() => Receiver([]).HandleConnectionAsync(stream));
        Assert.False(File.Exists(Path.Combine(_root, "IMG_0003.JPG")));
    }

    [Fact]
    public async Task A_declared_size_mismatch_prevents_recovery_even_after_the_grace_period()
    {
        byte[] body = await DvZipAsync(await PhotoArchiveAsync(new byte[5000]));
        byte[] requests = await AskAndUploadAsync(body, false, totalBytes: (body.Length + 1).ToString());
        var stream = new ScriptedStream(requests, resetAfterInput: false, silence: TimeSpan.FromMilliseconds(300));
        await Assert.ThrowsAsync<AirDropHttpException>(() =>
            Receiver([], TimeSpan.FromMilliseconds(50)).HandleConnectionAsync(stream));
        Assert.False(File.Exists(Path.Combine(_root, "IMG_0003.JPG")));
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public async Task A_trailer_claiming_a_payload_cannot_end_a_transfer(bool odc)
    {
        var archive = new MemoryStream();
        var writer = new CpioWriter(archive, odc);
        await writer.WriteFileAsync("./IMG_0003.JPG", new byte[5000]);
        int trailer = (int)archive.Length;
        await writer.CompleteAsync();
        byte[] bytes = archive.ToArray();
        // Set the final digit of the trailer's filesize field to one.
        bytes[trailer + (odc ? 75 : 61)] = (byte)'1';
        byte[] body = await DvZipAsync(bytes);
        byte[] requests = await AskAndUploadAsync(body, false, totalBytes: body.Length.ToString());
        var stream = new ScriptedStream(requests, resetAfterInput: false);
        await Assert.ThrowsAsync<CpioFormatException>(() => Receiver([]).HandleConnectionAsync(stream));
        Assert.False(File.Exists(Path.Combine(_root, "IMG_0003.JPG")));
    }

    [Fact]
    public async Task A_complete_archive_without_its_closing_chunk_is_saved_and_answered()
    {
        // omdrop-plugin PR #41: an iPhone on a slow Intel link sends the whole upload body,
        // never the closing 0-chunk, and waits for an answer. The archive is complete, so it
        // is saved and answered once nothing has come for the grace period. The body then
        // stays silent until the test's own deadline, as the phone would for two minutes.
        byte[] photo = new byte[5000];
        Random.Shared.NextBytes(photo);

        byte[] requests = await AskAndUploadAsync(await DvZipAsync(await PhotoArchiveAsync(photo)), closingChunk: false);

        var log = new List<string>();
        var stream = new ScriptedStream(requests, resetAfterInput: true, silence: Timeout.InfiniteTimeSpan);
        using var deadline = new CancellationTokenSource(TimeSpan.FromSeconds(20));

        AirDropTransferResult? result = await Receiver(log, TimeSpan.FromMilliseconds(200))
            .HandleConnectionAsync(stream, deadline.Token);

        Assert.NotNull(result);
        Assert.Equal(photo, await File.ReadAllBytesAsync(Path.Combine(_root, "IMG_0003.JPG")));
        Assert.Contains("upload complete (no closing chunk): 1 file(s), 5,000 bytes -> 200", log);
        Assert.Equal(["HTTP/1.1 200 OK", "HTTP/1.1 200 OK"], stream.Responses);
        Assert.Contains("Connection: close", stream.Heads[1]);
        Assert.Equal("connection closed after the upload", log[^1]);
    }

    [Fact]
    public async Task Closing_between_chunks_records_the_stage_and_keeps_no_unconfirmed_copy()
    {
        var body = await DvZipAsync(await PhotoArchiveAsync(new byte[5000], trailer: false));
        byte[] requests = await AskAndUploadAsync(body, closingChunk: false);
        var failures = new List<AirDropReceiveFailure>();
        var receiver = new AirDropReceiver(new AirDropReceiverOptions
        {
            DownloadDirectory = _root,
            ConsentHandler = (_, _) => Task.FromResult(true),
            ReceiveFailed = failures.Add
        });
        var error = await Assert.ThrowsAsync<AirDropHttpException>(() =>
            receiver.HandleConnectionAsync(new ScriptedStream(requests, resetAfterInput: false)));
        Assert.Contains("before a chunk header", error.Message);
        var failure = Assert.Single(failures);
        Assert.Equal(body.Length, failure.BodyBytes);
        Assert.False(failure.TrailerReached);
        Assert.Empty(AirDropFlowTests.LeftBehind(_root));
    }

    [Fact]
    public async Task An_archive_cut_before_its_trailer_is_not_saved_without_its_closing_chunk()
    {
        // Cut cleanly between members, an archive looks whole to a reader that does not insist
        // on the trailer, which is why omdrop's check insists on it. This one stops after its
        // first file, falls silent for longer than the grace, and then the phone gives up.
        byte[] photo = new byte[5000];
        Random.Shared.NextBytes(photo);

        byte[] body = await DvZipAsync(await PhotoArchiveAsync(photo, trailer: false));
        byte[] requests = await AskAndUploadAsync(body, closingChunk: false);

        var log = new List<string>();
        var stream = new ScriptedStream(requests, resetAfterInput: true, silence: TimeSpan.FromSeconds(1));

        await Assert.ThrowsAsync<IOException>(() =>
            Receiver(log, TimeSpan.FromMilliseconds(100)).HandleConnectionAsync(stream));

        Assert.Contains(
            $"upload failed after {body.Length:N0} body bytes: 2 member(s) complete, trailer not reached, dvzip ended cleanly after 1 block(s)",
            log);
        Assert.DoesNotContain(log, line => line.StartsWith("upload complete", StringComparison.Ordinal));
        Assert.Empty(AirDropFlowTests.LeftBehind(_root));
    }

    [Fact]
    public async Task Bytes_after_the_trailer_keep_an_upload_from_ending_without_its_closing_chunk()
    {
        // Complete means nothing after the trailer. Four bytes there, then silence: the upload
        // waits for the body to end, as every upload did before, and fails with the link.
        byte[] photo = new byte[5000];
        Random.Shared.NextBytes(photo);

        byte[] body = await DvZipAsync(await PhotoArchiveAsync(photo, afterTrailer: "more"u8.ToArray()));
        byte[] requests = await AskAndUploadAsync(body, closingChunk: false);

        var log = new List<string>();
        var stream = new ScriptedStream(requests, resetAfterInput: true, silence: TimeSpan.FromSeconds(1));

        await Assert.ThrowsAsync<IOException>(() =>
            Receiver(log, TimeSpan.FromMilliseconds(100)).HandleConnectionAsync(stream));

        Assert.Contains(log, line => line.StartsWith("upload failed after ", StringComparison.Ordinal)
            && line.EndsWith("2 member(s) complete, trailer reached, then 4 more bytes, dvzip ended cleanly after 1 block(s)", StringComparison.Ordinal));
        Assert.DoesNotContain(log, line => line.StartsWith("upload complete", StringComparison.Ordinal));
        Assert.Empty(AirDropFlowTests.LeftBehind(_root));
    }

    [Fact]
    public async Task A_gzip_upload_still_needs_its_closing_chunk()
    {
        // gzip's own end lies inside GZipStream, out of sight, so a gzip body is never taken as
        // complete early, even with the whole archive inside it.
        byte[] photo = new byte[5000];
        Random.Shared.NextBytes(photo);

        var gzip = new MemoryStream();
        await using (var compressor = new GZipStream(gzip, CompressionLevel.Optimal, leaveOpen: true))
            await compressor.WriteAsync(await PhotoArchiveAsync(photo));

        byte[] requests = await AskAndUploadAsync(gzip.ToArray(), closingChunk: false);

        var log = new List<string>();
        var stream = new ScriptedStream(requests, resetAfterInput: true, silence: TimeSpan.FromSeconds(1));

        await Assert.ThrowsAsync<IOException>(() =>
            Receiver(log, TimeSpan.FromMilliseconds(100)).HandleConnectionAsync(stream));

        Assert.Contains(log, line => line.StartsWith("upload failed after ", StringComparison.Ordinal)
            && line.EndsWith("trailer reached, gzip, whose end cannot be seen here", StringComparison.Ordinal));
        Assert.Empty(AirDropFlowTests.LeftBehind(_root));
    }

    [Fact]
    public async Task The_connection_is_closed_after_the_upload_is_answered()
    {
        // The 200 says Connection: close and the receiver stops there: a request sent after it
        // on the same connection is never read. omdrop-plugin PR #69 saw an iPhone show
        // "Sending" until a finished upload's connection was closed.
        byte[] photo = new byte[5000];
        Random.Shared.NextBytes(photo);

        byte[] requests = await AskAndUploadAsync(await DvZipAsync(await PhotoArchiveAsync(photo)), closingChunk: true,
            then: client => client.WriteRequestAsync("POST", "/Discover", PlistHeaders(),
                BinaryPlistWriter.Write(new Dictionary<string, object?>())));

        var log = new List<string>();
        var stream = new ScriptedStream(requests, resetAfterInput: false);

        AirDropTransferResult? result = await Receiver(log).HandleConnectionAsync(stream);

        Assert.NotNull(result);
        Assert.Contains("upload complete: 1 file(s), 5,000 bytes -> 200", log);
        Assert.Equal(["HTTP/1.1 200 OK", "HTTP/1.1 200 OK"], stream.Responses);
        Assert.Contains("Connection: close", stream.Heads[1]);
        Assert.DoesNotContain(log, line => line.StartsWith("request POST /Discover", StringComparison.Ordinal));
        Assert.Equal("connection closed after the upload", log[^1]);
    }

    /// <summary>
    /// Serves a fixed run of request bytes, then either ends cleanly or resets, as a phone
    /// does, optionally after a silence. Can also reset while a chosen response is being
    /// written, counted from 1.
    /// Records how much input was read, and the status lines written.
    /// </summary>
    private sealed class ScriptedStream(
        byte[] input, bool resetAfterInput, int failResponse = 0, TimeSpan? silence = null) : Stream
    {
        private readonly MemoryStream _input = new(input);
        private readonly List<string> _responses = [];
        private readonly List<string> _heads = [];

        public long Consumed => _input.Position;
        public IReadOnlyList<string> Responses => _responses;

        /// <summary>Each response's whole head, status line and headers.</summary>
        public IReadOnlyList<string> Heads => _heads;

        public override ValueTask<int> ReadAsync(Memory<byte> buffer, CancellationToken ct = default)
        {
            int read = _input.Read(buffer.Span);
            if (read > 0) return ValueTask.FromResult(read);

            // With a silence, the input runs out the way a phone that stopped sending does:
            // nothing more for that long, then the end or the reset.
            return silence is { } quiet ? AfterSilenceAsync(quiet, ct) : AtEnd();
        }

        private async ValueTask<int> AfterSilenceAsync(TimeSpan quiet, CancellationToken ct)
        {
            await Task.Delay(quiet, ct);
            return await AtEnd();
        }

        private ValueTask<int> AtEnd() =>
            resetAfterInput ? throw Reset("read data from") : ValueTask.FromResult(0);

        public override ValueTask WriteAsync(ReadOnlyMemory<byte> buffer, CancellationToken ct = default)
        {
            if (buffer.Span.StartsWith("HTTP/1.1 "u8))
            {
                string head = Encoding.ASCII.GetString(buffer.Span);
                _responses.Add(head[..head.IndexOf('\r')]);
                _heads.Add(head[..head.IndexOf("\r\n\r\n", StringComparison.Ordinal)]);

                if (_responses.Count == failResponse) throw Reset("write data to");
            }

            return ValueTask.CompletedTask;
        }

        private static IOException Reset(string what) =>
            new($"Unable to {what} the transport connection: Connection reset by peer.",
                new SocketException((int)SocketError.ConnectionReset));

        public override Task<int> ReadAsync(byte[] buffer, int offset, int count, CancellationToken ct) =>
            ReadAsync(buffer.AsMemory(offset, count), ct).AsTask();

        public override Task WriteAsync(byte[] buffer, int offset, int count, CancellationToken ct) =>
            WriteAsync(buffer.AsMemory(offset, count), ct).AsTask();

        public override int Read(byte[] buffer, int offset, int count) =>
            ReadAsync(buffer.AsMemory(offset, count)).AsTask().GetAwaiter().GetResult();

        public override void Write(byte[] buffer, int offset, int count) =>
            WriteAsync(buffer.AsMemory(offset, count)).AsTask().GetAwaiter().GetResult();

        public override Task FlushAsync(CancellationToken ct) => Task.CompletedTask;
        public override void Flush() { }
        public override bool CanRead => true;
        public override bool CanSeek => false;
        public override bool CanWrite => true;
        public override long Length => throw new NotSupportedException();
        public override long Position { get => throw new NotSupportedException(); set => throw new NotSupportedException(); }
        public override long Seek(long offset, SeekOrigin origin) => throw new NotSupportedException();
        public override void SetLength(long value) => throw new NotSupportedException();
    }
}

/// <summary>
/// Unpacking streams to disk, so its limits and its all-or-nothing rule are what stand
/// between an accepted sender and the machine's memory and disk. Every case here would have
/// passed through, or run out of memory in, the receiver that inflated uploads into RAM.
/// </summary>
public class StreamedExtractionTests : IDisposable
{
    private readonly string _root = Path.Combine(Path.GetTempPath(), $"windfall-streamed-{Guid.NewGuid():N}");

    public void Dispose()
    {
        try { Directory.Delete(_root, recursive: true); } catch { /* best effort */ }
        GC.SuppressFinalize(this);
    }

    private AirDropReceiver Receiver(
        long maxExtractedBytes = AirDropReceiverOptions.DefaultMaxExtractedBytes,
        int maxArchiveMembers = 100_000) => new(new AirDropReceiverOptions
    {
        DownloadDirectory = _root,
        ConsentHandler = (_, _) => Task.FromResult(true),
        MaxExtractedBytes = maxExtractedBytes,
        MaxArchiveMembers = maxArchiveMembers,
    });

    private static async Task<byte[]> ArchiveAsync(Func<CpioWriter, Task> build)
    {
        var output = new MemoryStream();
        var writer = new CpioWriter(output);
        await build(writer);
        await writer.CompleteAsync();
        return output.ToArray();
    }

    /// <summary>
    /// A newc header with no content after it. Built by hand, because CpioWriter will not
    /// write a header without the bytes it declares.
    /// </summary>
    private static byte[] BareHeader(string name, long size)
    {
        byte[] nameBytes = Encoding.UTF8.GetBytes(name);
        long[] fields = [1, CpioEntry.RegularFileMode, 0, 0, 1, 0, size, 0, 0, 0, 0, nameBytes.Length + 1, 0];

        var header = new List<byte>(Encoding.ASCII.GetBytes("070701" + string.Concat(fields.Select(f => f.ToString("x8")))));
        header.AddRange(nameBytes);
        header.Add(0);

        while (header.Count % 4 != 0) header.Add(0);
        return [.. header];
    }

    private static byte[] Noise(int length)
    {
        var bytes = new byte[length];
        Random.Shared.NextBytes(bytes);
        return bytes;
    }

    [Fact]
    public async Task A_header_claiming_more_than_the_cap_is_refused_before_anything_is_allocated()
    {
        // One header, four gigabytes claimed, no data. The old reader allocated whatever
        // the header said before reading a byte of content.
        byte[] archive = BareHeader("./huge.bin", 0xFFFF_FFFF);

        var failure = await Assert.ThrowsAsync<AirDropHttpException>(
            () => Receiver(maxExtractedBytes: 1024L * 1024 * 1024).ExtractAsync(new MemoryStream(archive), null, default));

        Assert.Contains("declare", failure.Message);
        Assert.Empty(AirDropFlowTests.LeftBehind(_root));
    }

    [Fact]
    public async Task Members_already_unpacked_are_removed_when_a_later_one_breaks_the_cap()
    {
        // Each member fits on its own; together they do not. The first is fully on disk,
        // in staging, by the time the second's header says too much.
        byte[] archive = await ArchiveAsync(async writer =>
        {
            await writer.WriteFileAsync("./first.bin", Noise(600_000));
            await writer.WriteFileAsync("./second.bin", Noise(600_000));
        });

        await Assert.ThrowsAsync<AirDropHttpException>(
            () => Receiver(maxExtractedBytes: 1024 * 1024).ExtractAsync(new MemoryStream(archive), null, default));

        Assert.Empty(AirDropFlowTests.LeftBehind(_root));
    }

    [Fact]
    public async Task An_archive_cut_off_part_way_leaves_nothing_behind()
    {
        // The common failure over AWDL: the link dies mid-transfer. The first member is
        // complete, the second is not, and a share must arrive whole or not at all.
        byte[] archive = await ArchiveAsync(async writer =>
        {
            await writer.WriteFileAsync("./first.bin", Noise(1000));
            await writer.WriteFileAsync("./second.bin", Noise(1000));
        });

        int cut = archive.Length - 800; // inside second.bin's content

        await Assert.ThrowsAsync<CpioFormatException>(
            () => Receiver().ExtractAsync(new MemoryStream(archive, 0, cut), null, default));

        Assert.Empty(AirDropFlowTests.LeftBehind(_root));
    }

    [Fact]
    public async Task An_upload_cut_off_after_its_trailer_is_still_a_failed_upload()
    {
        // Every member and the trailer arrived, then the body failed before its end. The
        // transport never said the body was complete, so nothing is kept.
        byte[] archive = await ArchiveAsync(writer => writer.WriteFileAsync("./photo.jpg", Noise(5000)));

        await Assert.ThrowsAsync<IOException>(
            () => Receiver().ExtractAsync(new FailsAtEndStream(archive), null, default));

        Assert.Empty(AirDropFlowTests.LeftBehind(_root));
    }

    [Fact]
    public async Task An_archive_with_too_many_members_is_refused()
    {
        byte[] archive = await ArchiveAsync(async writer =>
        {
            await writer.WriteDirectoryAsync(".");
            for (int i = 0; i < 5; i++)
                await writer.WriteFileAsync($"./empty{i}.txt", ReadOnlyMemory<byte>.Empty);
        });

        var failure = await Assert.ThrowsAsync<AirDropHttpException>(
            () => Receiver(maxArchiveMembers: 3).ExtractAsync(new MemoryStream(archive), null, default));

        Assert.Contains("more than 3 members", failure.Message);
        Assert.Empty(AirDropFlowTests.LeftBehind(_root));
    }

    [Fact]
    public async Task The_root_member_does_not_count_against_the_member_limit()
    {
        // iOS opens every archive with "."; a limit of one must still allow one real file.
        byte[] archive = await ArchiveAsync(async writer =>
        {
            await writer.WriteDirectoryAsync(".");
            await writer.WriteFileAsync("./IMG_0001.JPG", "jpeg"u8.ToArray());
        });

        AirDropTransferResult result = await Receiver(maxArchiveMembers: 1).ExtractAsync(new MemoryStream(archive), null, default);

        Assert.Single(result.Files);
    }

    /// <summary>Serves its bytes, then fails where a clean end would be, as a dropped link does.</summary>
    private sealed class FailsAtEndStream(byte[] content) : Stream
    {
        private readonly MemoryStream _inner = new(content);

        public override int Read(byte[] buffer, int offset, int count)
        {
            int read = _inner.Read(buffer, offset, count);
            return read > 0 ? read : throw new IOException("Connection reset before the body ended.");
        }

        public override ValueTask<int> ReadAsync(Memory<byte> buffer, CancellationToken ct = default)
        {
            int read = _inner.Read(buffer.Span);
            return read > 0 ? ValueTask.FromResult(read) : throw new IOException("Connection reset before the body ended.");
        }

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
}
