using System.Security.Cryptography;
using Windfall.Protocol;
using Windfall.Protocol.Discovery;
using Windfall.Protocol.Http;
using Windfall.Protocol.Tls;

// No real adapters. Two virtual radios and two TCP streams carry Windfall TLS traffic.
if (args is ["--simulate"]) return await RecoveryCheck.RunChildAsync();
bool ax211 = args is ["--ax211", ..];
if (ax211) args = args[1..];
if (ax211 && args is [var simulator, "--file-cases"])
{
    if (new DriveInfo(Path.GetTempPath()).AvailableFreeSpace < 1024L * 1024 * 1024)
    {
        Console.Error.WriteLine("The file selection test needs 1 GiB of free temporary space.");
        return 2;
    }
    using var timeout = new CancellationTokenSource(TimeSpan.FromMinutes(5));
    await LoopbackAsync(simulator, "Simulated-AX211", false, timeout.Token);
    await Interop.RunFileCasesAsync(simulator, timeout.Token);
    return 0;
}
if (ax211 && args is [var helper, "--revoke" or "--lose-reply" or "--lose-confirmation" or "--recovery" or "--reject-renewal" or "--mapped-limit"])
{
    int seconds = args[1] switch { "--recovery" => 120, "--reject-renewal" => 300, "--mapped-limit" => 1800, _ => 60 };
    using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(seconds));
    await InterruptedUpload.RunAsync(helper, args[1], timeout.Token);
    return 0;
}
int rounds = 1;
int[]? sizesMiB = args.Length == 2 ? args[1] switch
{
    "--large" => [10, 50, 100],
    "--stress" => [100, 500, 1024],
    // The RAM scheduler can prove generation even after all 31 IDs
    // have been used. Keep both endpoints alive across the entire lap.
    "--sustained" when ax211 => [1024, 1024, 1024, 1024, 1024],
    _ => null
} : null;
if (sizesMiB is not null) rounds = sizesMiB.Length;
else if (args.Length != 1 && (args.Length != 3 || args[1] != "--rounds"
    || !int.TryParse(args[2], out rounds) || rounds is < 1 or > 50))
{
    Console.Error.WriteLine("Usage: Windfall.UsbCheck [--ax211] <helper.exe> [--rounds 1..50 | --large | --stress]");
    Console.Error.WriteLine("       Windfall.UsbCheck --ax211 <helper.exe> --revoke | --lose-reply | --lose-confirmation | --recovery | --reject-renewal");
    Console.Error.WriteLine("       Windfall.UsbCheck --ax211 <helper.exe> --sustained | --file-cases | --mapped-limit");
    return 2;
}
if (sizesMiB is not null)
{
    // Room for the source, both spools, the Rust copy and the incoming copy.
    var temp = new DriveInfo(Path.GetTempPath());
    if (temp.AvailableFreeSpace < 6L * sizesMiB.Max() * 1024 * 1024)
    {
        Console.Error.WriteLine("Insufficient temporary disk space for the large transfer test.");
        return 2;
    }
}
using var deadline = new CancellationTokenSource(TimeSpan.FromSeconds(
    sizesMiB is null ? 55 + (rounds - 1) * 5 : Math.Max(300, sizesMiB.Sum())));
await LoopbackAsync(args[0], ax211 ? "Simulated-AX211" : "Simulated-T2U", sizesMiB is not null, deadline.Token);
await Interop.RunAsync(args[0], rounds, sizesMiB, deadline.Token);
return 0;

static async Task LoopbackAsync(string helper, string expectedPeer, bool large, CancellationToken ct)
{
    await using var radio = new T2uTransport(helper, simulate: true);
    if (radio.CanReachAppleDevices) throw new IOException("Expected an isolated simulation.");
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
        if (peer.InstanceName != expectedPeer) throw new IOException($"Expected {expectedPeer}, got {peer.InstanceName}.");
        var path = Path.Combine(folder.FullName, "test.bin");
        var data = RandomNumberGenerator.GetBytes(65537);
        await File.WriteAllBytesAsync(path, data, ct);
        var file = AirDropOutgoingFile.FromPath(path);
        // Kill the first stream during an accepted upload, then make sure a
        // fresh connection can still decline or succeed with the same name.
        await InterruptAsync(radio, peer, client, server, folder.FullName, file, flags, ct);
        if (large)
        {
            // Exercise both a broken pipe and the ambiguous case where the
            // phone got the whole request but disconnected before replying.
            string path2 = Path.Combine(folder.FullName, "disconnect.bin");
            await File.WriteAllBytesAsync(path2, RandomNumberGenerator.GetBytes(4 * 1024 * 1024), ct);
            var sample = AirDropOutgoingFile.FromPath(path2);
            async Task DropConnectionAsync(bool readAll)
            {
                await using var listener = radio.AcceptAsync(8770, ct).GetAsyncEnumerator();
                if (!await listener.MoveNextAsync()) throw new IOException("Missing connection.");
                await using var raw = listener.Current;
                await using var tls = await AirDropTls.AuthenticateAsServerAsync(raw, server, ct);
                await using var http = new HttpConnection(tls, ownsStream: false);
                var ask = await http.ReadRequestHeadAsync(ct);
                if (ask?.Target != "/Ask") throw new IOException("Missing offer.");
                await http.ReadBodyAsync(ask.Headers, 65536, ct);
                await http.WriteResponseAsync(200, "OK", new(), ReadOnlyMemory<byte>.Empty, ct);
                var upload = await http.ReadRequestHeadAsync(ct);
                if (upload?.Target != "/Upload") throw new IOException("Missing upload.");
                await using var body = http.OpenBody(upload.Headers);
                if (readAll) await body.CopyToAsync(Stream.Null, ct);
                else await body.ReadExactlyAsync(new byte[1024 * 1024], ct);
            }
            foreach (bool readAll in new[] { false, true })
            {
                await using var prepared = await AwdlUpload.PrepareAsync([sample], peer, ct);
                var drop = DropConnectionAsync(readAll);
                await using (var raw = await radio.ConnectAsync(peer, ct))
                await using (var tls = await AirDropTls.AuthenticateAsClientAsync(raw, client, ct))
                await using (var session = new AirDropSenderSession(tls, flags, prepared: prepared))
                {
                    if (!await session.AskAsync(new("Test", "Windows", "1234", AirDropAskRequest.FinderBundleId,
                        [sample.ToEntry()]), ct)) throw new IOException("Offer declined.");
                    try
                    {
                        await session.UploadAsync([sample], null, ct);
                        throw new InvalidOperationException("A disconnected upload was reported as successful.");
                    }
                    catch (Exception ex) when (ex is IOException or AirDropHttpException)
                    {
                        await drop.WaitAsync(ct);
                        if (prepared.RequestWritten != readAll || prepared.BodyBytesWritten == 0 ||
                            (prepared.BodyBytesWritten == prepared.Length) != readAll)
                            throw new IOException("Unexpected interruption stage.", ex);
                        Console.WriteLine($"Lost connection: {ex.GetBaseException().HResult:X8}, {prepared.BodyBytesWritten} local bytes.");
                    }
                }
                radio.RestartBrowse();
                if (!await browser.MoveNextAsync() || browser.Current.InstanceName != peer.InstanceName ||
                    ReferenceEquals(peer, browser.Current))
                    throw new IOException("Failed to rediscover after interruption.");
                peer = browser.Current;
                Console.WriteLine(readAll ? "PASS: Missing final response was not success. Rediscovered peer."
                    : "PASS: Receiver disconnected at 1 MiB. Rediscovered peer.");
            }
        }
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
