using System.Security.Cryptography;
using Windfall.Protocol;
using Windfall.Protocol.Discovery;
using Windfall.Protocol.Tls;

// No real adapters. Two virtual radios and two TCP streams carry Windfall TLS traffic.
int rounds = 1;
if (args.Length != 1 && (args.Length != 3 || args[1] != "--rounds"
    || !int.TryParse(args[2], out rounds) || rounds is < 1 or > 50))
{
    Console.Error.WriteLine("Usage: Windfall.UsbCheck <windfall-t2u.exe> [--rounds 1..50]");
    return 2;
}
using var deadline = new CancellationTokenSource(TimeSpan.FromSeconds(55 + (rounds - 1) * 5));
await LoopbackAsync(args[0], deadline.Token);
await Interop.RunAsync(args[0], rounds, deadline.Token);
return 0;

static async Task LoopbackAsync(string helper, CancellationToken ct)
{
    await using var radio = new T2uTransport(helper, simulate: true);
    var folder = Directory.CreateTempSubdirectory("windfall-usb-check-");
    try
    {
        using var client = AirDropCertificate.CreateSelfSigned("Test-Sender");
        using var server = AirDropCertificate.CreateSelfSigned("Test-Receiver");
        var flags = AirDropReceiverFlags.SupportsDvZip | AirDropReceiverFlags.SupportsMixedTypes;
        await using var ad = await radio.AdvertiseAsync(new("Test-PC", 8770, flags), ct);
        Console.WriteLine("Simulated link ready.");
        await using var browser = radio.BrowseAsync(ct).GetAsyncEnumerator();
        if (!await browser.MoveNextAsync()) throw new IOException("No simulated peer.");
        var peer = browser.Current;
        Console.WriteLine($"Discovered {peer.InstanceName} at {peer.EndPoint}");
        if (peer.InstanceName != "Simulated-T2U") throw new IOException("Unexpected simulated peer.");
        var path = Path.Combine(folder.FullName, "test.bin");
        var data = RandomNumberGenerator.GetBytes(65537);
        await File.WriteAllBytesAsync(path, data, ct);
        var file = AirDropOutgoingFile.FromPath(path);
        // Kill the first stream during an accepted upload, then make sure a
        // fresh connection can still decline or succeed with the same name.
        await InterruptAsync(radio, peer, client, server, folder.FullName, file, flags, ct);
        foreach (bool allow in new[] { false, true })
        {
            int asks = 0;
            var receiver = new AirDropReceiver(new AirDropReceiverOptions
            {
                DownloadDirectory = Path.Combine(folder.FullName, "inbox"),
                ConsentHandler = (_, _) => { asks++; return Task.FromResult(allow); },
                Flags = flags,
                EarlyAskReply = allow,
                Log = Console.WriteLine
            });
            async Task<AirDropTransferResult?> ReceiveAsync()
            {
                await using var listener = radio.AcceptAsync(8770, ct).GetAsyncEnumerator();
                if (!await listener.MoveNextAsync()) throw new IOException("Missing connection.");
                await using var raw = listener.Current;
                await using var tls = await AirDropTls.AuthenticateAsServerAsync(raw, server, ct);
                return await receiver.HandleConnectionAsync(tls, ct);
            }
            var receiving = ReceiveAsync();
            await using (var raw = await radio.ConnectAsync(peer, ct))
            await using (var tls = await AirDropTls.AuthenticateAsClientAsync(raw, client, ct))
            await using (var session = new AirDropSenderSession(tls, flags))
            {
                await session.DiscoverAsync(ct);
                var ask = new AirDropAskRequest("Test", "Windows", "1234", AirDropAskRequest.FinderBundleId, [file.ToEntry()]);
                if (await session.AskAsync(ask, ct) != allow) throw new IOException("Wrong consent response.");
                if (allow) await session.UploadAsync([file], null, ct);
            }
            var result = await receiving.WaitAsync(ct);
            if (asks != 1 || (result is not null) != allow) throw new IOException("Unexpected receiver result.");
            if (allow && !data.SequenceEqual(await File.ReadAllBytesAsync(result!.Files.Single(), ct)))
                throw new IOException("Contents changed in transfer.");
            Console.WriteLine(allow ? "PASS: 65537 bytes identical." : "PASS: Declined transfer.");
        }
    }
    finally { folder.Delete(recursive: true); }
}

static async Task InterruptAsync(T2uTransport radio, AirDropPeer peer,
    System.Security.Cryptography.X509Certificates.X509Certificate2 client,
    System.Security.Cryptography.X509Certificates.X509Certificate2 server, string folder,
    AirDropOutgoingFile file, AirDropReceiverFlags flags, CancellationToken ct)
{
    string target = Path.Combine(folder, "inbox");
    Directory.CreateDirectory(target);
    var receiver = new AirDropReceiver(new AirDropReceiverOptions
    {
        DownloadDirectory = target,
        ConsentHandler = (_, _) => Task.FromResult(true),
        Flags = flags,
        EarlyAskReply = false
    });
    async Task ReceiveAsync()
    {
        await using var listener = radio.AcceptAsync(8770, ct).GetAsyncEnumerator();
        if (!await listener.MoveNextAsync()) throw new IOException("Missing simulation stream.");
        await using var raw = listener.Current;
        await using var tls = await AirDropTls.AuthenticateAsServerAsync(raw, server, ct);
        try
        {
            if (await receiver.HandleConnectionAsync(tls, ct) is not null)
                throw new InvalidOperationException("Partial upload accepted.");
        }
        catch (Exception e) when (e is IOException or Windfall.Protocol.Http.AirDropHttpException
            or InvalidDataException or Windfall.Protocol.Archive.CpioFormatException)
        { }
    }
    var receiving = ReceiveAsync();
    await using (var raw = await radio.ConnectAsync(peer, ct))
    await using (var tls = await AirDropTls.AuthenticateAsClientAsync(raw, client, ct))
    await using (var session = new AirDropSenderSession(tls, flags))
    {
        if (!await session.AskAsync(new("Test", "Windows", "1234", AirDropAskRequest.FinderBundleId, [file.ToEntry()]), ct))
            throw new IOException("Test offer was declined.");
        await tls.WriteAsync("POST /Upload HTTP/1.1\r\nContent-Type: application/x-dvzip\r\nTransfer-Encoding: chunked\r\n\r\n10000\r\n"u8.ToArray(), ct);
        await tls.WriteAsync(new byte[] { 0, 0, 0, 32, 120, 156 }, ct);
        await tls.FlushAsync(ct);
    }
    await receiving.WaitAsync(ct);
    if (Directory.EnumerateFileSystemEntries(target).Any()) throw new IOException("Partial upload left files.");
    Console.WriteLine("PASS: Interrupted upload left no files.");
}
