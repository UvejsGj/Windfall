using System.Net;
using System.Net.NetworkInformation;
using System.Net.Sockets;
using System.Runtime.CompilerServices;
using System.Threading.Channels;

namespace Windfall.Protocol.Discovery;

/// <summary>
/// Discovery over ordinary network interfaces, using mDNS the way Bonjour does.
///
/// WHO THIS CAN REACH. Any peer that browses `_airdrop._tcp.local` on a normal
/// interface: another Windfall instance, opendrop, and a Mac started with
/// `defaults write com.apple.NetworkBrowser BrowseAllInterfaces -bool true`.
///
/// For an iPhone, use <see cref="OnAwdl"/> with a running radio provider. The normal
/// LAN transport cannot create an AWDL link.
/// </summary>
public sealed class InfraWifiTransport : IAirDropTransport
{
    private readonly MulticastDns _mdns = new();
    private readonly Channel<AirDropPeer> _discovered = Channel.CreateUnbounded<AirDropPeer>();
    private readonly ServiceAssembler _assembler;
    private readonly AwdlLink? _link;
    private readonly CancellationTokenSource _disposed = new();
    private TcpListener? _listener;
    private readonly object _gate = new();

    private AirDropServiceRecord? _advertised;
    private readonly string _hostName = $"{Environment.MachineName.ToLowerInvariant()}.local";
    private bool _started;

    public InfraWifiTransport() : this(null) { }

    internal InfraWifiTransport(AwdlLink? link)
    {
        _link = link;
        _assembler = new ServiceAssembler(Name, link);
    }

    public static InfraWifiTransport OnAwdl() => new(AwdlLink.Find());
    public string Name => _link is null ? "infra-wifi" : AwdlLink.InterfaceName;
    public bool CanReachAppleDevices => _link is not null;
    public bool IsLinkCurrent => _link?.IsCurrent() ?? true;

    public static string CheckAwdl()
    {
        var link = AwdlLink.Find();
        return $"awdl0 is up (IPv6 interface {link.Index}). No peer or transfer has been verified.";
    }

    /// <summary>Where mDNS was joined, as "name/family". Empty until first used.</summary>
    public IReadOnlyList<string> ListeningOn => _mdns.InterfaceNames;

    private void EnsureStarted()
    {
        lock (_gate)
        {
            if (_started) return;

            _mdns.MessageReceived += OnMessage;
            _mdns.Start(_link);
            _started = true;
        }
    }

    // ---- advertising -------------------------------------------------------

    public async Task<IAsyncDisposable> AdvertiseAsync(AirDropServiceRecord record, CancellationToken ct = default)
    {
        EnsureStarted();

        // A phone can connect as soon as it hears the first announcement.
        if (_link is not null)
        {
            if (_listener is not null) throw new InvalidOperationException("Already listening on awdl0.");
            if (record.Port is < 1 or > 65535) throw new ArgumentOutOfRangeException(nameof(record));
            _listener = OpenListener(record.Port);
        }
        _advertised = record;
        _assembler.OwnInstance = record.InstanceName;

        // Announce unsolicited as well as answering queries: a peer that is already
        // browsing will not send a fresh query just because we arrived. Twice, a second
        // apart, as RFC 6762 (section 8.3) requires: multicast is never acknowledged, and a
        // single announcement is easily lost, over AWDL most of all.
        for (int attempt = 0; attempt < 2; attempt++)
        {
            if (attempt > 0) await Task.Delay(TimeSpan.FromSeconds(1), ct);
            await _mdns.SendAsync(Announcement(record), ct);
        }

        return new Advertisement(this, record);
    }

    private sealed class Advertisement(InfraWifiTransport owner, AirDropServiceRecord record) : IAsyncDisposable
    {
        public async ValueTask DisposeAsync()
        {
            // Stop answering first, so no query can be answered after the goodbye.
            owner._advertised = null;

            await AirDropRecords.SendGoodbyeAsync(
                AirDropRecords.BuildGoodbye(record, owner._hostName),
                owner._mdns.SendAsync);
        }
    }

    /// <summary>
    /// Addresses to publish. Prefers interfaces that have a default gateway, which
    /// excludes virtual switches — the WSL adapter, Hyper-V, VM host-only networks —
    /// whose addresses are unreachable from anywhere a real peer could be. A peer that
    /// walks advertised addresses in order would otherwise stall on one of those before
    /// reaching a useful one.
    ///
    /// Falls back to publishing everything when no interface has a gateway. An isolated
    /// link is exactly the situation AirDrop exists for, and advertising nothing would be
    /// worse than advertising too much.
    /// </summary>
    private static IEnumerable<IPAddress> LocalAddresses()
    {
        var routable = new List<IPAddress>();
        var everything = new List<IPAddress>();

        foreach (NetworkInterface nic in NetworkInterface.GetAllNetworkInterfaces())
        {
            if (nic.OperationalStatus != OperationalStatus.Up) continue;
            if (nic.NetworkInterfaceType == NetworkInterfaceType.Loopback) continue;
            if (OperatingSystem.IsWindows() && nic.Name.Equals(AwdlLink.InterfaceName, StringComparison.OrdinalIgnoreCase))
                continue;

            IPInterfaceProperties properties = nic.GetIPProperties();

            bool hasGateway = properties.GatewayAddresses.Any(g =>
                g.Address is { } gateway
                && !gateway.Equals(IPAddress.Any)
                && !gateway.Equals(IPAddress.IPv6Any));

            foreach (UnicastIPAddressInformation info in properties.UnicastAddresses)
            {
                // Link-local IPv6 is what AirDrop actually uses, and a routable IPv4 is
                // what makes the Mac BrowseAllInterfaces path work. Both are worth
                // publishing; neither alone covers both peers we can reach.
                if (!info.Address.IsIPv6LinkLocal && info.Address.AddressFamily != AddressFamily.InterNetwork)
                    continue;

                everything.Add(info.Address);
                if (hasGateway) routable.Add(info.Address);
            }
        }

        return routable.Count > 0 ? routable : everything;
    }

    internal Dns.DnsMessage Announcement(AirDropServiceRecord record) =>
        AirDropRecords.BuildAnnouncement(record, _hostName, _link is null ? LocalAddresses() : [_link.Address]);

    // ---- browsing ----------------------------------------------------------

    public async IAsyncEnumerable<AirDropPeer> BrowseAsync([EnumeratorCancellation] CancellationToken ct = default)
    {
        EnsureStarted();

        using var lifetime = CancellationTokenSource.CreateLinkedTokenSource(ct, _disposed.Token);
        var token = lifetime.Token;
        // Re-query periodically. mDNS is lossy by design and a peer that appeared after
        // our first query would otherwise never be found.
        async Task QueryAsync()
        {
            try
            {
                while (!token.IsCancellationRequested)
                {
                    if (!IsLinkCurrent) throw new IOException("AWDL disconnected. Restart discovery.");
                    await _mdns.SendAsync(AirDropRecords.BuildQuery(), token);
                    await Task.Delay(TimeSpan.FromSeconds(3), token);
                }
            }
            catch (OperationCanceledException) when (token.IsCancellationRequested) { }
            catch (Exception ex) { _discovered.Writer.TryComplete(ex); }
        }

        Task query = QueryAsync();
        try
        {
            await foreach (AirDropPeer peer in _discovered.Reader.ReadAllAsync(token))
                yield return peer;
        }
        finally
        {
            lifetime.Cancel();
            await query;
        }
    }

    private async Task RespondAsync(AirDropServiceRecord record)
    {
        try { await _mdns.SendAsync(Announcement(record), _disposed.Token); }
        catch (Exception ex) when (ex is SocketException or ObjectDisposedException or OperationCanceledException) { }
    }

    private void OnMessage(ReceivedDnsMessage received)
    {
        AirDropServiceRecord? advertised = _advertised;

        // Browse questions, and questions about this receiver's own records, get the whole
        // set: refreshing and resolving need answers too, or the entry expires on the peer.
        if (AirDropRecords.IsQueryForService(received.Message)
            || (advertised is not null && AirDropRecords.AsksAboutInstance(received.Message, advertised, _hostName)))
        {
            if (advertised is not null)
            {
                _ = RespondAsync(advertised);
            }

            return;
        }

        lock (_gate)
        {
            foreach (AirDropPeer peer in _assembler.Absorb(received.Message, received.InterfaceIndex))
                _discovered.Writer.TryWrite(peer);
        }
    }

    // ---- connections -------------------------------------------------------

    public async Task<Stream> ConnectAsync(AirDropPeer peer, CancellationToken ct = default)
    {
        var destination = _link?.PeerEndpoint(peer.EndPoint) ?? peer.EndPoint;
        if (!IsLinkCurrent) throw new IOException("AWDL disconnected. Restart discovery.");
        var client = new TcpClient(destination.AddressFamily);

        try
        {
            if (_link is not null) client.Client.Bind(new IPEndPoint(_link.Address, 0));
            await client.ConnectAsync(destination, ct);
            return client.GetStream();
        }
        catch
        {
            client.Dispose();
            throw;
        }
    }

    internal TcpListener OpenListener(int port)
    {
        // Dual-mode so one listener serves both the IPv6 link-local path a real peer
        // would use and the IPv4 path a test peer on the LAN is likely to use.
        var listener = new TcpListener(_link?.Address ?? IPAddress.IPv6Any, port);
        listener.Server.SetSocketOption(SocketOptionLevel.IPv6, SocketOptionName.IPv6Only, _link is not null);
        listener.Start();
        return listener;
    }

    public async IAsyncEnumerable<Stream> AcceptAsync(
        int port,
        [EnumeratorCancellation] CancellationToken ct = default)
    {
        var listener = _listener ?? OpenListener(port);
        using var lifetime = CancellationTokenSource.CreateLinkedTokenSource(ct, _disposed.Token);
        try
        {
            while (!lifetime.IsCancellationRequested)
            {
                TcpClient client;

                try
                {
                    var pending = listener.AcceptTcpClientAsync(lifetime.Token).AsTask();
                    // CLI receive has no parallel browse loop to notice a provider restart.
                    if (_link is not null)
                    {
                        while (!pending.IsCompleted)
                        {
                            if (await Task.WhenAny(pending, Task.Delay(TimeSpan.FromSeconds(3), lifetime.Token)) == pending) break;
                            if (lifetime.IsCancellationRequested) break;
                            if (IsLinkCurrent) continue;
                            lifetime.Cancel();
                            try { (await pending).Dispose(); } catch (OperationCanceledException) { }
                            throw new IOException("AWDL disconnected. Restart the receiver.");
                        }
                    }
                    client = await pending;
                }
                catch (OperationCanceledException) { yield break; }

                if (_link is not null && (client.Client.RemoteEndPoint is not IPEndPoint remote ||
                    !_link.Accepts(remote.Address, _link.Index) || !IsLinkCurrent))
                {
                    client.Dispose();
                    continue;
                }
                yield return client.GetStream();
            }
        }
        finally
        {
            listener.Stop();
            if (_listener == listener) _listener = null;
        }
    }

    public async ValueTask DisposeAsync()
    {
        _disposed.Cancel();
        _listener?.Stop();
        await _mdns.DisposeAsync();
        _disposed.Dispose();
    }
}
