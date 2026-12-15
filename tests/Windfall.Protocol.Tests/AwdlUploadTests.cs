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
