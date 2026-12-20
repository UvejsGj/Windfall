using System.Globalization;
using System.Net;
using System.Security.Cryptography.X509Certificates;
using Windfall.Cli;
using Windfall.Protocol;
using Windfall.Protocol.Discovery;
using Windfall.Protocol.Tls;

// Windfall CLI. LAN by default, --awdl for an active local radio, --bridge for a relay.
//
//   receive [--dir <path>]   advertise over mDNS and accept transfers
//   send <file> [file...]    browse for a peer, ask, and upload
//   browse                   list peers and stop
//
// This reaches another Windfall instance, opendrop, or a Mac running with
// BrowseAllInterfaces enabled. iPhones require an AWDL provider.

if (args.Length == 0)
{
    PrintUsage();
    return 1;
}

using var stopping = new CancellationTokenSource();
Console.CancelKeyPress += (_, e) => { e.Cancel = true; stopping.Cancel(); };

try
{
    bool useAwdl = args.Contains("--awdl", StringComparer.OrdinalIgnoreCase);
    if (args.Contains("--t2u", StringComparer.OrdinalIgnoreCase) && (useAwdl ||
        args.Contains("--bridge", StringComparer.OrdinalIgnoreCase) || args.Contains("--yes", StringComparer.OrdinalIgnoreCase)))
        throw new ArgumentException("Use --t2u alone and confirm each incoming AirDrop.");
    if (useAwdl && (args.Contains("--bridge", StringComparer.OrdinalIgnoreCase)
                    || args.Contains("--yes", StringComparer.OrdinalIgnoreCase)))
        throw new ArgumentException("Use --awdl without --bridge or --yes. Confirm each incoming AirDrop.");
    if (args[0].Equals("check-radio", StringComparison.OrdinalIgnoreCase))
    {
        if (args.Length != 1) throw new ArgumentException("Use check-radio without additional options.");
        if (!OperatingSystem.IsWindows()) throw new InvalidOperationException("Use check-awdl outside Windows.");
        return RadioDiagnostics.Read().Print(Console.Out);
    }
    if (args[0].Equals("check-awdl", StringComparison.OrdinalIgnoreCase))
    {
        Console.WriteLine(InfraWifiTransport.CheckAwdl());
        return 0;
    }
    if (args[0].Equals("radio-stop", StringComparison.OrdinalIgnoreCase))
    {
        if (!OperatingSystem.IsWindows()) throw new InvalidOperationException("Radio control requires Windows.");
        Console.WriteLine("This ends the provider's On-Demand session, including any active transfer.");
        Console.Write("Type STOP to request Wi-Fi back, or press Enter to cancel. ");
        if (Console.ReadLine() != "STOP") return 1;
        await using var radio = new WindowsRadio();
        try { await radio.ReleaseAsync(); }
        catch (OperationCanceledException) { throw new IOException("The radio service did not confirm shutdown."); }
        Console.WriteLine("The service reports the radio is off. Check Wi-Fi connectivity separately.");
        return 0;
    }

    return args[0].ToLowerInvariant() switch
    {
        "receive" => await ReceiveAsync(args, stopping.Token),
        "send" => await SendAsync(args, stopping.Token),
        "browse" => await BrowseAsync(args, stopping.Token),
        _ => PrintUsage(),
    };
}
catch (OperationCanceledException)
{
    Console.WriteLine("\nStopped.");
    return 0;
}
catch (Exception ex) when (ex is InvalidOperationException or ArgumentException ||
    ex is IOException && args.Contains("--t2u", StringComparer.OrdinalIgnoreCase))
{
    Console.Error.WriteLine(PeerText.Printable(ex.Message));
    return 1;
}
catch (Exception ex)
{
    // Left to the runtime, a failure prints its message raw, and messages quote the peer: a
    // rejected upload carries the receiver's own reason phrase. The messages are cleaned; the
    // stack trace is ours and stays, since a tool that hides where it failed is worse.
    for (Exception? e = ex; e is not null; e = e.InnerException)
        Console.Error.WriteLine($"{e.GetType().Name}: {PeerText.Printable(e.Message)}");

    Console.Error.WriteLine(ex.StackTrace);
    return 1;
}

static int PrintUsage()
{
    Console.WriteLine("""
        Windfall - an AirDrop implementation for Windows

          windfall receive [--dir <path>] [--port <n>] [--flags <hex>] [--yes] [--no-early-ask]
          windfall send [--to <name>| --peer <host>] [--icon <image>] <file> [file...]
          windfall browse                   list nearby peers
          windfall check-awdl               inspect the local AirDrop link without sending anything
          windfall check-radio              inspect Windows radio prerequisites without waking a provider
          windfall radio-stop               request an On-Demand radio shutdown (Windows)

        Add --awdl to receive, send or browse on a running awdl0 interface only.
        Add --t2u to use the dedicated Archer USB radio with WinUSB.
        Add --bridge <host> to any command to use a Linux box running OWL as the radio.

        On an ordinary network, reaches another Windfall instance, opendrop, or a Mac with
        `defaults write com.apple.NetworkBrowser BrowseAllInterfaces -bool true`.

        Ordinary Windows Wi-Fi cannot discover iPhones. See docs/windows-awdl.md.
        """);

    return 1;
}

static async Task<int> ReceiveAsync(string[] args, CancellationToken ct)
{
    string directory = ArgumentValue(args, "--dir")
        ?? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), "Downloads", "Windfall");

    bool autoAccept = args.Contains("--yes", StringComparer.OrdinalIgnoreCase);

    await using IAirDropTransport transport = CreateTransport(args);
    Directory.CreateDirectory(directory);

    // --flags overrides what the TXT record advertises, so a session can test what iOS does
    // in response: whether it still attaches a preview, and whether it picks DVZip or gzip.
    var flags = AirDropReceiverFlags.SupportsDvZip | AirDropReceiverFlags.SupportsMixedTypes;

    if (ArgumentValue(args, "--flags") is { } flagText)
    {
        string digits = flagText.StartsWith("0x", StringComparison.OrdinalIgnoreCase) ? flagText[2..] : flagText;

        if (!int.TryParse(digits, NumberStyles.HexNumber, CultureInfo.InvariantCulture, out int parsed))
        {
            Console.Error.WriteLine($"--flags takes hex, such as 0x0A or 0. Got '{flagText}'.");
            return 1;
        }

        flags = (AirDropReceiverFlags)parsed;
    }

    Console.WriteLine($"Advertising flags 0x{(int)flags:X2} ({flags})");

    // Early-ask is the default: /Ask is answered before its preview-laden body is read,
    // which is what stops iOS timing the exchange out on a slow link, and the upload is not
    // read until the prompt is answered. --early-ask is still accepted so older runbooks
    // work; --no-early-ask restores the classic order for comparison.
    bool earlyAsk = !args.Contains("--no-early-ask", StringComparer.OrdinalIgnoreCase);
    Console.WriteLine(earlyAsk
        ? "Early-ask on: /Ask is answered first; the upload is read only once the prompt says yes."
        : "Early-ask off: /Ask is answered after the prompt, as Apple's own receivers do.");

    var receiver = new AirDropReceiver(new AirDropReceiverOptions
    {
        ComputerName = Environment.MachineName,
        DownloadDirectory = directory,
        Flags = flags,
        ConsentHandler = autoAccept ? AutoAcceptAsync : PromptAsync,
        EarlyAskReply = earlyAsk,
        Log = line => Console.WriteLine(ConsoleText.LogLine(DateTime.Now, line)),
    });

    // --port lets a second receiver share the machine with the app, which already holds
    // 8770. The SRV record carries the port, so browsers find it wherever it listens.
    int port = int.TryParse(ArgumentValue(args, "--port"), out int requested) ? requested : AirDropServiceRecord.DefaultPort;

    string instance = (transport as T2uTransport)?.InstanceId
        ?? $"{Environment.MachineName}-{Guid.NewGuid().ToString("N")[..6]}";
    var record = new AirDropServiceRecord(instance, port, flags);

    await using IAsyncDisposable advertisement = await transport.AdvertiseAsync(record, ct);

    Console.WriteLine($"Receiving as '{instance}' on port {record.Port}");

    if (transport is InfraWifiTransport infra)
        Console.WriteLine($"mDNS on {string.Join(", ", infra.ListeningOn)}");
    Console.WriteLine($"Saving to {directory}");
    Console.WriteLine("Ctrl+C to stop.\n");

    using X509Certificate2 certificate = AirDropCertificate.CreateSelfSigned(Environment.MachineName);

    await foreach (Stream raw in transport.AcceptAsync(record.Port, ct))
    {
        // One connection at a time is deliberate: a consent prompt on the console cannot
        // sensibly be answered for two senders at once.
        bool handshakeDone = false;

        try
        {
            await using var ssl = await AirDropTls.AuthenticateAsServerAsync(raw, certificate, ct);
            handshakeDone = true;

            AirDropTransferResult? result = await receiver.HandleConnectionAsync(ssl, ct);

            if (result is not null)
            {
                // The paths end in names the sender chose.
                Console.WriteLine($"Received {result.Files.Count} file(s), {result.TotalBytes:N0} bytes:");
                foreach (string file in result.Files) Console.WriteLine($"  {PeerText.Printable(file)}");
                Console.WriteLine();
            }
        }
        catch (Exception ex) when (ex is not OperationCanceledException)
        {
            // Exception messages quote what the peer sent: a refused member name, a bad cpio
            // header, an HTTP line. LogLine cleans them.
            Console.Error.WriteLine(ConsoleText.ConnectionError(DateTime.Now, handshakeDone, ex.Message));
        }
        finally
        {
            await raw.DisposeAsync();
        }
    }

    return 0;
}

static Task<bool> AutoAcceptAsync(AirDropAskRequest request, CancellationToken ct)
{
    // --yes exists so the receiver can be driven from a script or a test. It
    // removes the consent prompt, which is the protocol's only real security
    // boundary, so it says so loudly rather than accepting in silence.
    foreach (string line in ConsoleText.DescribeRequest(request, autoAccepted: true))
        Console.WriteLine(line);

    return Task.FromResult(true);
}

static Task<bool> PromptAsync(AirDropAskRequest request, CancellationToken ct)
{
    Console.WriteLine();

    foreach (string line in ConsoleText.DescribeRequest(request, autoAccepted: false))
        Console.WriteLine(line);

    Console.Write("Accept? [y/N] ");
    string? answer = Console.ReadLine();

    bool accepted = answer?.Trim().StartsWith('y') == true;
    Console.WriteLine(accepted ? "Accepted." : "Declined.");

    return Task.FromResult(accepted);
}

static async Task<int> BrowseAsync(string[] args, CancellationToken ct)
{
    await using IAirDropTransport transport = CreateTransport(args);

    Console.WriteLine("Browsing for AirDrop peers (Ctrl+C to stop)...\n");

    using var window = CancellationTokenSource.CreateLinkedTokenSource(ct);
    window.CancelAfter(TimeSpan.FromSeconds(15));

    int found = 0;

    try
    {
        await foreach (AirDropPeer peer in transport.BrowseAsync(window.Token))
        {
            // The instance name is whatever the peer advertised over mDNS.
            Console.WriteLine($"  {PeerText.Printable(peer.ToString())}");
            found++;
        }
    }
    catch (OperationCanceledException) { }

    Console.WriteLine($"\n{found} peer(s).");

    if (found == 0)
        Console.WriteLine(transport.CanReachAppleDevices
            ? "No peers. Check the radio and select Everyone for 10 Minutes on the unlocked iPhone."
            : "No peers. On Windows, iPhone discovery requires --awdl with an active provider or --bridge.");

    return 0;
}

static async Task<int> SendAsync(string[] args, CancellationToken ct)
{
    // Parse positionals by hand rather than filtering out anything starting with "--":
    // that filter drops the flag but keeps its value, so `send --to foo a.jpg` would
    // try to send a file literally named "foo".
    var paths = new List<string>();
    string? filter = null;
    string? peerHost = null;
    int peerPort = AirDropServiceRecord.DefaultPort;

    for (int i = 1; i < args.Length; i++)
    {
        if (string.Equals(args[i], "--to", StringComparison.OrdinalIgnoreCase))
        {
            if (++i < args.Length) filter = args[i];
            continue;
        }

        if (string.Equals(args[i], "--bridge", StringComparison.OrdinalIgnoreCase))
        {
            if (++i < args.Length) { /* consumed by CreateTransport */ }
            continue;
        }

        if (string.Equals(args[i], "--icon", StringComparison.OrdinalIgnoreCase))
        {
            if (++i < args.Length) { /* read below, once the paths are validated */ }
            continue;
        }

        if (string.Equals(args[i], "--peer", StringComparison.OrdinalIgnoreCase))
        {
            if (++i < args.Length) peerHost = args[i];
            continue;
        }

        if (string.Equals(args[i], "--port", StringComparison.OrdinalIgnoreCase))
        {
            if (++i < args.Length) int.TryParse(args[i], out peerPort);
            continue;
        }

        if (args[i].StartsWith("--")) continue;

        paths.Add(args[i]);
    }

    if (paths.Count == 0)
    {
        Console.Error.WriteLine("No files given.");
        return 1;
    }

    foreach (string path in paths)
    {
        if (File.Exists(path) || Directory.Exists(path)) continue;

        Console.Error.WriteLine($"Not found: {path}");
        return 1;
    }

    // --icon attaches a file's bytes, unexamined, as the /Ask preview. It is for the first
    // session against a real Apple receiver: the same send with no icon, with a JPEG, and
    // with opendrop's JPEG 2000 tells "the preview format matters" apart from everything
    // else that could make an iPhone refuse a request.
    byte[]? icon = null;

    if (ArgumentValue(args, "--icon") is { } iconPath)
    {
        if (!File.Exists(iconPath))
        {
            Console.Error.WriteLine($"Not found: {iconPath}");
            return 1;
        }

        icon = await File.ReadAllBytesAsync(iconPath, ct);
        Console.WriteLine($"Attaching a {icon.Length:N0}-byte preview ({PreviewImage.Sniff(icon)})");
    }

    await using IAirDropTransport transport = CreateTransport(args);

    AirDropPeer? target = null;

    if (peerHost is not null)
    {
        if ((transport is InfraWifiTransport { CanReachAppleDevices: true } || transport is T2uTransport)
            && (!IPAddress.TryParse(peerHost, out var address) || !address.IsIPv6LinkLocal))
            throw new ArgumentException("With --awdl or --t2u, --peer requires a link-local IPv6 literal.");
        // Skip discovery entirely. Useful whenever multicast cannot reach the peer - a
        // WSL NAT boundary, a router that drops mDNS - since the app-layer protocol is
        // what this is meant to exercise, not our mDNS implementation.
        // Try a literal first. A scoped link-local like fe80::1%45 is exactly what
        // an IPv6-only peer needs, and pushing it through DNS resolution loses the
        // scope - which makes the address unroutable rather than merely wrong.
        IPAddress[] addresses = IPAddress.TryParse(peerHost, out IPAddress? literal)
            ? [literal]
            : await Dns.GetHostAddressesAsync(peerHost, ct);

        if (addresses.Length == 0)
        {
            Console.Error.WriteLine($"Could not resolve '{peerHost}'.");
            return 1;
        }

        // Without a TXT record the peer's capabilities are unknown, so assume it
        // supports nothing optional. That selects gzip over DVZip, which is the safe
        // assumption about an implementation that never told us what it understands.
        target = new AirDropPeer(
            peerHost,
            new IPEndPoint(addresses[0], peerPort),
            AirDropReceiverFlags.None,
            "direct");
    }
    else
    {
        Console.WriteLine("Looking for a peer...");

        using var window = CancellationTokenSource.CreateLinkedTokenSource(ct);
        window.CancelAfter(TimeSpan.FromSeconds(15));

        try
        {
            await foreach (AirDropPeer peer in transport.BrowseAsync(window.Token))
            {
                if (filter is not null
                    && !peer.InstanceName.Contains(filter, StringComparison.OrdinalIgnoreCase))
                {
                    Console.WriteLine($"  skipping {PeerText.Printable(peer.InstanceName)} (does not match --to {filter})");
                    continue;
                }

                target = peer;
                break;
            }
        }
        catch (OperationCanceledException) { }
    }

    if (target is null)
    {
        Console.Error.WriteLine("No peer found.");
        return 1;
    }

    Console.WriteLine($"Sending to {PeerText.Printable(target.ToString())}");

    var files = paths.Select(AirDropOutgoingFile.FromPath).ToList();
    var usb = transport as T2uTransport;
    await using var prepared = usb is null ? null : await AwdlUpload.PrepareAsync(files, target, ct);

    using X509Certificate2 certificate = AirDropCertificate.CreateSelfSigned(Environment.MachineName);

    async Task<bool> Confirm(AirDropReceiverIdentity? identity)
    {
        if (identity is not null)
            Console.WriteLine($"Peer identifies as '{PeerText.Printable(identity.ComputerName)}' ({PeerText.Printable(identity.ModelName)})");
        if (usb is null) return true;
        Console.Write("Check the receiver name. Send to this device? [y/N] ");
        return string.Equals(await Console.In.ReadLineAsync(ct), "y", StringComparison.OrdinalIgnoreCase);
    }
    await using var session = await AirDropSenderSession.OpenAsync(transport, target, certificate, prepared, Confirm, ct);
    if (session is null) return 1;
    var request = new AirDropAskRequest(
        Environment.MachineName,
        "Windows",
        usb?.InstanceId ?? Guid.NewGuid().ToString(),
        AirDropAskRequest.FinderBundleId,
        files.Select(f => f.ToEntry()).ToList(),
        FileIcon: icon);

    Console.WriteLine("Waiting for the peer to accept...");

    if (!await session.AskAsync(request, ct))
    {
        Console.Error.WriteLine("Declined.");
        return 1;
    }

    Console.WriteLine($"Accepted. Uploading via {(session.UsesDvZip ? "DVZip" : "gzip")}...");
    long totalBytes = prepared?.Length ?? files.Sum(f => f.TotalBytes);
    var progress = new Progress<long>(sent =>
    {
        if (totalBytes > 0) Console.Write($"\r  {sent * 100 / totalBytes,3}%");
    });

    await session.UploadAsync(files, progress, ct);
    Console.WriteLine();

    Console.WriteLine("Done.");
    return 0;
}


/// <summary>
/// Select exactly one path. An explicit AWDL request must never fall back to the LAN.
/// </summary>
static IAirDropTransport CreateTransport(string[] args)
{
    if (args.Contains("--t2u", StringComparer.OrdinalIgnoreCase))
    {
        var radio = new T2uTransport();
        radio.Synchronized += () => Console.WriteLine("Archer synchronized with a nearby AWDL peer.");
        return radio;
    }
    if (args.Contains("--awdl", StringComparer.OrdinalIgnoreCase))
        return InfraWifiTransport.OnAwdl();

    string? bridge = ArgumentValue(args, "--bridge");

    if (bridge is null) return new InfraWifiTransport();

    Console.WriteLine($"Using bridge at {bridge}");
    return new BridgeTransport(bridge);
}
static string? ArgumentValue(string[] args, string name)
{
    int index = Array.FindIndex(args, a => string.Equals(a, name, StringComparison.OrdinalIgnoreCase));
    return index >= 0 && index + 1 < args.Length ? args[index + 1] : null;
}
