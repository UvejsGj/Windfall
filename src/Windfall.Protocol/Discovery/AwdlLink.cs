using System.Net;
using System.Net.NetworkInformation;
using System.Net.Sockets;

namespace Windfall.Protocol.Discovery;

/// <summary>An existing AWDL link. Creating this object never reconfigures a radio.</summary>
internal sealed record AwdlLink(string Id, int Index, IPAddress Address)
{
    public const string InterfaceName = "awdl0";

    public static AwdlLink Find()
    {
        var nic = NetworkInterface.GetAllNetworkInterfaces().FirstOrDefault(n =>
            n.Name.Equals(InterfaceName, StringComparison.OrdinalIgnoreCase));
        if (nic is null)
            throw new InvalidOperationException("No awdl0 interface. Start an AWDL radio provider first.");
        if (nic.OperationalStatus != OperationalStatus.Up ||
            !nic.Supports(NetworkInterfaceComponent.IPv6) ||
            nic.NetworkInterfaceType == NetworkInterfaceType.Loopback)
            throw new InvalidOperationException("awdl0 is offline or has no IPv6 support.");

        var properties = nic.GetIPProperties();
        int index = properties.GetIPv6Properties()?.Index ?? 0;
        var addresses = properties.UnicastAddresses
            .Where(a => a.Address.IsIPv6LinkLocal &&
                        (!OperatingSystem.IsWindows() ||
                         a.DuplicateAddressDetectionState == DuplicateAddressDetectionState.Preferred))
            .Select(a => a.Address);
        return Select(nic.Id, index, addresses);
    }

    internal static AwdlLink Select(string id, int index, IEnumerable<IPAddress> addresses)
    {
        // A tunnel might have both Windows' random link-local and an EUI-64 address
        // derived from the AWDL MAC. Apple peers need the latter when both exist.
        if (index <= 0) throw new InvalidOperationException("No IPv6 interface index for awdl0.");
        var candidates = addresses.Where(a => a.IsIPv6LinkLocal && (a.ScopeId == 0 || a.ScopeId == index))
            .Select(a => new IPAddress(a.GetAddressBytes(), index)).Distinct().ToArray();
        var eui64 = candidates.Where(a => a.GetAddressBytes() is
            [_, _, _, _, _, _, _, _, _, _, _, 0xff, 0xfe, _, _, _]).ToArray();
        if (candidates.Length == 0)
            throw new InvalidOperationException("Waiting for a usable link-local IPv6 address on awdl0.");
        if (candidates.Length > 1 && eui64.Length != 1)
            throw new InvalidOperationException("More than one possible AWDL address. Check the radio provider.");
        return new(id, index, eui64.Length == 1 ? eui64[0] : candidates[0]);
    }

    public bool IsCurrent()
    {
        try { return this == Find(); }
        catch (Exception e) when (e is InvalidOperationException or NetworkInformationException) { return false; }
    }

    public bool Accepts(IPAddress source, int index) =>
        Index == index && source.IsIPv6LinkLocal && (source.ScopeId == 0 || source.ScopeId == Index)
        && !source.GetAddressBytes().AsSpan().SequenceEqual(Address.GetAddressBytes());

    public IPEndPoint PeerEndpoint(IPEndPoint peer)
    {
        if (!Accepts(peer.Address, Index))
            throw new ArgumentException("The peer must have a link-local IPv6 address on awdl0.");
        return new(new IPAddress(peer.Address.GetAddressBytes(), Index), peer.Port);
    }

    public IPEndPoint MulticastEndpoint => new(new IPAddress(MulticastDns.Ipv6Group.GetAddressBytes(), Index), MulticastDns.Port);
}
