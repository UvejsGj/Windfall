using System.Net;
using Windfall.Protocol.Archive;
using Windfall.Protocol.Compression;
using Windfall.Protocol.Discovery;
using Windfall.Protocol.Http;
using Windfall.Protocol.Plist;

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
        var transfer = Assert.IsAssignableFrom<IReadOnlyDictionary<string, object?>>(offer["TransferID"]);
        string id = Assert.IsType<string>(transfer["id"]);
        Assert.True(Guid.TryParseExact(id, "D", out _));
        Assert.Equal(id.ToUpperInvariant(), id);
        Assert.Contains("files", Assert.IsAssignableFrom<IReadOnlyDictionary<string, object?>>(offer["TransferType"]).Keys);
        File.WriteAllText(file.LocalPath, "later change");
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

    public void Dispose() => _temp.Delete(recursive: true);
}
