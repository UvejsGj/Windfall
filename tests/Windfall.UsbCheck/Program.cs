using System.Security.Cryptography;
using Windfall.Protocol;
using Windfall.Protocol.Discovery;
using Windfall.Protocol.Tls;

// No real adapters. Two virtual radios and two TCP streams carry Windfall TLS traffic.
if (args.Length != 1) throw new ArgumentException("Specify the path to the built windfall-t2u.exe");
using var deadline = new CancellationTokenSource(TimeSpan.FromSeconds(35));
var ct = deadline.Token;
await using var radio = new T2uTransport(args[0], simulate: true);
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
    foreach (bool allow in new[] { false, true })
    {
        int asks = 0;
        var receiver = new AirDropReceiver(new AirDropReceiverOptions {
            DownloadDirectory = Path.Combine(folder.FullName, "inbox"),
            ConsentHandler = (_, _) => { asks++; return Task.FromResult(allow); },
            Flags = flags, EarlyAskReply = allow, Log = Console.WriteLine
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
