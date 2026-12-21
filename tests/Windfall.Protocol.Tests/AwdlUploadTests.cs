using System.Net;
using System.Net.Sockets;
using Windfall.Protocol.Archive;
using Windfall.Protocol.Compression;
using Windfall.Protocol.Discovery;
using Windfall.Protocol.Http;
using Windfall.Protocol.Plist;
using Windfall.Protocol.Tls;

namespace Windfall.Protocol.Tests;

public sealed class AwdlUploadTests : IDisposable
{
    private readonly DirectoryInfo _temp = Directory.CreateTempSubdirectory("windfall-prepare-");
    private static AirDropPeer Peer => new("peer", new IPEndPoint(IPAddress.Parse("fe80::1"), 8770), 0, "Test");
    private AirDropOutgoingFile FileWith(string name, string content)
    {
        string path = Path.Combine(_temp.FullName, name);
        File.WriteAllText(path, content);
        return AirDropOutgoingFile.FromPath(path);
    }

    private static AirDropAskRequest Ask(AirDropOutgoingFile file) =>
        new("PC", "Windows", "020304050607", AirDropAskRequest.FinderBundleId, [file.ToEntry()]);

    [Fact]
    public async Task Offer_and_chunked_upload_share_an_id_and_exact_compressed_size()
    {
        var file = FileWith("photo-ë.txt", "first");
        await using var prepared = await AwdlUpload.PrepareAsync([file], Peer, default);
        var offer = Assert.IsAssignableFrom<IReadOnlyDictionary<string, object?>>(
            BinaryPlistReader.Parse(BinaryPlistWriter.Write(prepared.Offer(Ask(file)))));
        var entry = Assert.Single(AirDropAskRequest.FromPlist(offer).Files);
        Assert.Equal("public.plain-text", entry.FileType);
        Assert.False(entry.ConvertMediaFormats);
        Assert.DoesNotContain("FileIcon", prepared.Offer(Ask(file) with { FileIcon = [1, 2, 3] }).Keys);
        var transfer = Assert.IsAssignableFrom<IReadOnlyDictionary<string, object?>>(offer["TransferID"]);
        string id = Assert.IsType<string>(transfer["id"]);
        Assert.True(Guid.TryParseExact(id, "D", out _));
        Assert.Equal(id.ToUpperInvariant(), id);
        Assert.Contains("files", Assert.IsAssignableFrom<IReadOnlyDictionary<string, object?>>(offer["TransferType"]).Keys);
        File.WriteAllText(file.LocalPath, "later change");
        Assert.Equal(5, prepared.FileBytes);
        using var wire = new MemoryStream();
        await using var connection = new HttpConnection(wire, ownsStream: false);
        await prepared.SendAsync(connection, [file], null, default);
        Assert.True(prepared.RequestWritten);
        wire.Position = 0;
        var head = Assert.IsType<HttpRequestHead>(await connection.ReadRequestHeadAsync());
        Assert.True(head.Headers.IsChunked);
        Assert.Equal("[fe80::1]:8770", head.Headers["Host"]);
        Assert.Equal(id, head.Headers["TransferID"]);
        Assert.Equal("application/x-dvzip", head.Headers["Content-Type"]);
        var bytes = await connection.ReadBodyAsync(head.Headers, 1024 * 1024);
        Assert.Equal(bytes.LongLength, prepared.Length);
        Assert.Equal(bytes.Length.ToString(), head.Headers["TotalBytes"]);
        using var decoded = new MemoryStream();
        await DvZip.DecompressAsync(new MemoryStream(bytes), decoded);
        Assert.True(decoded.ToArray().AsSpan().StartsWith("070707"u8));
        decoded.Position = 0;
        var archive = new CpioReader(decoded);
        Assert.Equal(".", (await archive.ReadNextAsync())!.Name);
        Assert.Equal("./photo-ë.txt", (await archive.ReadNextAsync())!.Name);
        using var contents = new MemoryStream();
        await archive.CopyContentToAsync(contents);
        Assert.Equal("first"u8.ToArray(), contents.ToArray());
        Assert.Null(await archive.ReadNextAsync());
        await Assert.ThrowsAsync<InvalidOperationException>(() => prepared.SendAsync(connection, [file], null, default));
    }

    [Fact]
    public async Task Prepared_chunks_use_one_write_each_even_for_short_final_reads()
    {
        const int payload = 65536 - 8;
        foreach (int tail in new[] { 0, 1, 15, 16, 255, 256, 4095, 4096, payload - 1 })
        {
            byte[] bytes = System.Security.Cryptography.RandomNumberGenerator.GetBytes(payload + tail);
            using var wire = new UploadWire();
            var body = new ChunkedWriteStream(wire);
            int written = 0;
            await body.CopyFromAsync(new MemoryStream(bytes), n => written += n, default);
            await body.CompleteAsync();
            Assert.Equal(tail == 0 ? 2 : 3, wire.Writes);
            Assert.Equal(bytes.Length, written);
            wire.Position = 0;
            await using var reader = new HttpConnection(wire, false);
            var decoded = await reader.ReadBodyAsync(new HttpHeaders().Set("Transfer-Encoding", "chunked"), 2 * payload);
            Assert.True(bytes.AsSpan().SequenceEqual(decoded));
        }
    }

    private sealed class UploadWire(int breakOn = -1) : MemoryStream
    {
        internal int Writes { get; private set; }
        public override ValueTask WriteAsync(ReadOnlyMemory<byte> buffer, CancellationToken ct = default)
        {
            if (++Writes == breakOn) throw new IOException("Pipe is broken.");
            return base.WriteAsync(buffer, ct);
        }
    }

    [Fact]
    public async Task Mid_upload_disconnect_counts_only_finished_chunks_and_never_replays()
    {
        var file = FileWith("sample.zip", "");
        File.WriteAllBytes(file.LocalPath, System.Security.Cryptography.RandomNumberGenerator.GetBytes(200_000));
        await using var prepared = await AwdlUpload.PrepareAsync([file], Peer, default);
        using var wire = new UploadWire(breakOn: 3); // request head, one chunk, then a broken pipe
        await using var http = new HttpConnection(wire, false);
        await Assert.ThrowsAsync<IOException>(() => prepared.SendAsync(http, [file], null, default));
        Assert.Equal(65536 - 8, prepared.BodyBytesWritten);
        Assert.False(prepared.RequestWritten);
        Assert.True(prepared.BodyBytesWritten < prepared.Length);
        Assert.False(prepared.ConfirmationMissing);
        Assert.False(wire.ToArray().AsSpan().EndsWith("\r\n0\r\n\r\n"u8));
        await Assert.ThrowsAsync<InvalidOperationException>(() => prepared.SendAsync(http, [file], null, default));
        Assert.Equal(3, wire.Writes);
    }

    [Fact]
    public async Task All_body_bytes_do_not_imply_the_final_chunk_was_sent()
    {
        var file = FileWith("tail.txt", "small");
        await using var prepared = await AwdlUpload.PrepareAsync([file], Peer, default);
        using var wire = new UploadWire(breakOn: 3); // headers, whole body, failing terminator
        await using var http = new HttpConnection(wire, false);
        await Assert.ThrowsAsync<IOException>(() => prepared.SendAsync(http, [file], null, default));
        Assert.Equal(prepared.Length, prepared.BodyBytesWritten);
        Assert.False(prepared.RequestWritten);
        Assert.True(prepared.ConfirmationMissing);
        await Assert.ThrowsAsync<InvalidOperationException>(() => prepared.SendAsync(http, [file], null, default));
        Assert.Equal(3, wire.Writes);
    }

    [Theory]
    [InlineData(0)]
    [InlineData(1)]
    [InlineData(131071)]
    [InlineData(131072)]
    [InlineData(524288)]
    [InlineData(1048583)]
    public async Task Batched_encoding_preserves_block_order_and_wire_bytes(int bytes)
    {
        var source = new byte[bytes];
        new Random(11).NextBytes(source);
        // Alternate easy and difficult blocks across two batches.
        for (int i = 0; i + 131072 <= bytes; i += 262144)
            Array.Clear(source, i, 131072);
        async Task<byte[]> Encode(int batchSize)
        {
            using var output = new MemoryStream();
            await using var encoder = new DvZipWriteStream(output, 131072, batchSize);
            for (int pos = 0; pos < bytes; pos += 50000)
                await encoder.WriteAsync(source.AsMemory(pos, Math.Min(50000, bytes - pos)));
            await encoder.CompleteAsync();
            return output.ToArray();
        }
        byte[] encoded = await Encode(4);
        byte[] serial = await Encode(1);
        Assert.True(encoded.AsSpan().SequenceEqual(serial));
        using var decoded = new MemoryStream();
        await DvZip.DecompressAsync(new MemoryStream(encoded), decoded);
        Assert.True(decoded.ToArray().AsSpan().SequenceEqual(source));
    }

    [Fact]
    public async Task A_failed_batch_is_never_replayed_at_disposal()
    {
        using var wire = new UploadWire(breakOn: 2);
        await using (var encoder = new DvZipWriteStream(wire, 1024, 4))
        {
            await Assert.ThrowsAsync<IOException>(() => encoder.WriteAsync(new byte[4096]).AsTask());
        }
        Assert.Equal(2, wire.Writes);
    }

    private sealed class TestPhone(string? final = null) : MemoryStream
    {
        private bool _accepted;
        public override async ValueTask<int> ReadAsync(Memory<byte> buffer, CancellationToken ct = default)
        {
            if (_accepted)
            {
                if (final is not null)
                {
                    var response = System.Text.Encoding.ASCII.GetBytes(final);
                    response.CopyTo(buffer);
                    return response.Length;
                }
                await Task.Delay(Timeout.InfiniteTimeSpan, ct);
                return 0;
            }
            _accepted = true;
            var ok = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"u8.ToArray();
            ok.CopyTo(buffer);
            return ok.Length;
        }
    }

    [Fact]
    public async Task Missing_upload_response_times_out_and_requires_another_offer()
    {
        var file = FileWith("one", "some data");
        await using var prepared = await AwdlUpload.PrepareAsync([file], Peer, default);
        using var wire = new TestPhone();
        await using var session = new AirDropSenderSession(wire, Peer.Flags, prepared: prepared)
        {
            UploadIdleTimeout = TimeSpan.FromMilliseconds(150)
        };
        using var guard = new CancellationTokenSource(TimeSpan.FromSeconds(5));
        Assert.True(await session.AskAsync(Ask(file), guard.Token));
        await Assert.ThrowsAsync<TimeoutException>(() => session.UploadAsync([file], ct: guard.Token));
        Assert.Equal(prepared.Length, prepared.BodyBytesWritten);
        Assert.True(prepared.RequestWritten);
        Assert.True(prepared.ConfirmationMissing);
        await Assert.ThrowsAsync<InvalidOperationException>(() => session.UploadAsync([file]));
    }

    [Theory]
    [InlineData(true, 200)]
    [InlineData(true, 403)]
    [InlineData(false, 200)]
    [InlineData(false, 403)]
    public async Task A_complete_reply_consumes_consent_exactly_once(bool spool, int status)
    {
        var file = FileWith("one", "data");
        await using var prepared = spool ? await AwdlUpload.PrepareAsync([file], Peer, default) : null;
        using var wire = new TestPhone($"HTTP/1.1 {status} Reply\r\nContent-Length: 0\r\n\r\n");
        await using var session = new AirDropSenderSession(wire, Peer.Flags, prepared: prepared);
        Assert.True(await session.AskAsync(Ask(file)));
        if (status == 200) await session.UploadAsync([file]);
        else await Assert.ThrowsAsync<AirDropHttpException>(() => session.UploadAsync([file]));
        if (prepared is not null) Assert.False(prepared.ConfirmationMissing);
        long bytes = wire.Length;
        await Assert.ThrowsAsync<InvalidOperationException>(() => session.UploadAsync([file]));
        Assert.Equal(bytes, wire.Length);
    }

    [Fact]
    public async Task Rejected_or_changed_selection_never_sends_a_body()
    {
        var a = FileWith("one", "one");
        var b = FileWith("two", "two");
        await using var prepared = await AwdlUpload.PrepareAsync([a], Peer, default);
        Assert.Throws<InvalidOperationException>(() => prepared.Offer(Ask(b)));
        using var wire = new MemoryStream();
        await using var connection = new HttpConnection(wire, ownsStream: false);
        await Assert.ThrowsAsync<InvalidOperationException>(() => prepared.SendAsync(connection, [b], null, default));
        await using var session = new AirDropSenderSession(wire, Peer.Flags, prepared: prepared);
        await Assert.ThrowsAsync<InvalidOperationException>(() => session.UploadAsync([a]));
        Assert.Equal(0, wire.Length);
    }

    [Fact]
    public async Task Cancelled_ambiguous_or_off_link_selections_are_refused()
    {
        var a = FileWith("one", "one");
        var external = Peer with { EndPoint = new IPEndPoint(IPAddress.Loopback, 8770) };
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => AwdlUpload.PrepareAsync([a], Peer, new CancellationToken(true)));
        await Assert.ThrowsAsync<ArgumentException>(() => AwdlUpload.PrepareAsync([a, a], Peer, default));
        await Assert.ThrowsAsync<ArgumentException>(() => AwdlUpload.PrepareAsync([a], external, default));
    }

    [Fact]
    public async Task Odc_rejects_size_overflow_before_writing_a_header()
    {
        using var wire = new MemoryStream();
        var archive = new CpioWriter(wire, odc: true);
        await Assert.ThrowsAsync<CpioFormatException>(() => archive.WriteFileAsync("./large", Stream.Null, 1L << 33));
        Assert.Equal(0, wire.Length);
    }

    private sealed class LoopbackOnly : IAirDropTransport
    {
        public readonly TcpListener Listener = new(IPAddress.Loopback, 0);
        public int Connections;
        public string Name => "Loopback";
        public bool CanReachAppleDevices => false;
        public async Task<Stream> ConnectAsync(AirDropPeer peer, CancellationToken ct)
        {
            Connections++;
            var socket = new Socket(SocketType.Stream, ProtocolType.Tcp);
            try
            {
                await socket.ConnectAsync(Listener.LocalEndpoint, ct);
                return new NetworkStream(socket, ownsSocket: true);
            }
            catch { socket.Dispose(); throw; }
        }
        public IAsyncEnumerable<Stream> AcceptAsync(int port, CancellationToken ct) => throw new NotSupportedException();
        public Task<IAsyncDisposable> AdvertiseAsync(AirDropServiceRecord record, CancellationToken ct) => throw new NotSupportedException();
        public IAsyncEnumerable<AirDropPeer> BrowseAsync(CancellationToken ct) => throw new NotSupportedException();
        public ValueTask DisposeAsync() { Listener.Stop(); return ValueTask.CompletedTask; }
    }

    [Theory]
    [InlineData(false, false)]
    [InlineData(true, true)]
    [InlineData(true, false)]
    public async Task Confirmation_and_certificate_continuity_precede_the_offer(bool confirm, bool rotate)
    {
        using var deadline = new CancellationTokenSource(TimeSpan.FromSeconds(12));
        var ct = deadline.Token;
        using var client = AirDropCertificate.CreateSelfSigned("Sender");
        using var original = AirDropCertificate.CreateSelfSigned("Receiver");
        using var changed = AirDropCertificate.CreateSelfSigned("Receiver");
        await using var link = new LoopbackOnly();
        link.Listener.Start();
        var file = FileWith("test.txt", "test");
        await using var prepared = await AwdlUpload.PrepareAsync([file], Peer, ct);
        async Task Serve()
        {
            using (var initial = await link.Listener.AcceptTcpClientAsync(ct))
            {
                await using var tls = await AirDropTls.AuthenticateAsServerAsync(initial.GetStream(), original, ct);
                await using var http = new HttpConnection(tls, ownsStream: false);
                var first = await http.ReadRequestHeadAsync(ct);
                Assert.Equal("/Discover", first!.Target);
                await http.ReadBodyAsync(first.Headers, 65536, ct);
                var identity = new AirDropReceiverIdentity("Phone", "Test");
                await http.WriteResponseAsync(200, "OK", new(), BinaryPlistWriter.Write(identity.ToPlist()), ct);
                Assert.Null(await http.ReadRequestHeadAsync(ct));
            }
            if (!confirm) return;
            using var second = await link.Listener.AcceptTcpClientAsync(ct);
            await using var secure = await AirDropTls.AuthenticateAsServerAsync(second.GetStream(), rotate ? changed : original, ct);
            if (rotate)
            {
                // Schannel may reset the connection on immediate client disposal.
                try { Assert.Equal(0, await secure.ReadAsync(new byte[1], ct)); }
                catch (IOException ex) when (ex.InnerException is SocketException
                    { SocketErrorCode: SocketError.ConnectionReset }) { }
                return;
            }
            await using var connection = new HttpConnection(secure, ownsStream: false);
            var offer = await connection.ReadRequestHeadAsync(ct);
            Assert.Equal("/Ask", offer!.Target);
            await connection.ReadBodyAsync(offer.Headers, 65536, ct);
            await connection.WriteResponseAsync(403, "Declined", new(), Array.Empty<byte>(), ct);
            Assert.Null(await connection.ReadRequestHeadAsync(ct));
        }
        var serving = Serve();
        Task<AirDropSenderSession?> Open() => AirDropSenderSession.OpenAsync(link, Peer, client, prepared,
            identity => Task.FromResult(confirm && identity?.ComputerName == "Phone"), ct);
        if (rotate)
        {
            var error = await Assert.ThrowsAsync<IOException>(Open);
            Assert.Contains("certificate changed", error.Message);
        }
        else
        {
            await using var session = await Open();
            if (!confirm) Assert.Null(session);
            else Assert.False(await session!.AskAsync(Ask(file), ct));
        }
        await serving;
        Assert.Equal(confirm ? 2 : 1, link.Connections);
    }

    public void Dispose() => _temp.Delete(recursive: true);
}
