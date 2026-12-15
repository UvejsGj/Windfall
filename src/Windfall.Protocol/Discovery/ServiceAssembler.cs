using System.Net;
using Windfall.Protocol.Dns;

namespace Windfall.Protocol.Discovery;

/// <summary>
/// Assembles AirDrop peers out of mDNS records that arrive piecemeal.
///
/// A service is described across four record types — PTR names the instance, SRV gives
/// its host and port, TXT carries the capability flags, and A/AAAA resolve the host —
/// and they need not arrive together or in order. This holds the partial state until an
/// instance has enough to be usable. On AWDL a changed endpoint is reported again.
///
/// Shared by every transport, because the assembly is identical whether the records came
/// off a local multicast socket or were relayed from a bridge. Only the delivery differs.
/// </summary>
public sealed class ServiceAssembler
{
    private readonly string _transportName;
    private readonly AwdlLink? _link;

    public ServiceAssembler(string transportName) : this(transportName, null) { }
    internal ServiceAssembler(string transportName, AwdlLink? link, TimeProvider? clock = null)
    {
        _transportName = transportName;
        _link = link;
        _clock = clock ?? TimeProvider.System;
    }

    // A phone may send the link-local address before the service binding,
    // in a different response. Keep a short, bounded cache on this AWDL link.
    private readonly TimeProvider _clock;
    private readonly Dictionary<string, (IPAddress Address, DateTimeOffset Until)> _earlyAddresses =
        new(StringComparer.OrdinalIgnoreCase);

    private sealed class Pending
    {
        public string? Host;
        public ushort Port;
        public AirDropReceiverFlags Flags;
        public IPAddress? Address;
        public int InterfaceIndex;
        public IPEndPoint? Reported;
    }

    private readonly Dictionary<string, Pending> _pending = new(StringComparer.OrdinalIgnoreCase);

    /// <summary>Instance name we advertise ourselves, so we never report ourselves as a peer.</summary>
    public string? OwnInstance { get; set; }

    /// <summary>
    /// Folds one message in and returns any peers that became complete as a result.
    /// The interface index is carried through because a link-local address is not
    /// routable without it, and the two arrive from different places.
    /// </summary>
    public IReadOnlyList<AirDropPeer> Absorb(DnsMessage message, int interfaceIndex)
    {
        if (!message.IsResponse || (_link is not null && interfaceIndex != _link.Index)) return [];

        // Some Apple responses put AAAA before SRV. Process the service names first.
        foreach (DnsRecord record in message.Answers.Concat(message.Additionals).OrderBy(r => r is AddressRecord))
        {
            if (_link is not null)
            {
                if (record is AddressRecord a && !_link.Accepts(a.Address, interfaceIndex)) continue;
                if (record.Ttl == 0)
                {
                    if (record is AddressRecord expired)
                    {
                        if (_earlyAddresses.TryGetValue(record.Name, out var cached)
                            && expired.Address.Equals(cached.Address)) _earlyAddresses.Remove(record.Name);
                        foreach (var slot in _pending.Values)
                            if (record.Name.Equals(slot.Host, StringComparison.OrdinalIgnoreCase)
                                && expired.Address.Equals(slot.Address)) slot.Address = null;
                    }
                    if (record is SrvRecord) _pending.Remove(record.Name);
                    if (record is PtrRecord ptr && ptr.Name.Equals(AirDropServiceRecord.ServiceType,
                        StringComparison.OrdinalIgnoreCase)) _pending.Remove(ptr.Target);
                    continue;
                }
            }
            AbsorbRecord(record, interfaceIndex);
        }

        return Complete();
    }

    private void AbsorbRecord(DnsRecord record, int interfaceIndex)
    {
        bool underService = record.Name.EndsWith("." + AirDropServiceRecord.ServiceType, StringComparison.OrdinalIgnoreCase);

        switch (record)
        {
            case PtrRecord ptr when ptr.Name.Equals(AirDropServiceRecord.ServiceType, StringComparison.OrdinalIgnoreCase)
                && ptr.Target.EndsWith("." + AirDropServiceRecord.ServiceType, StringComparison.OrdinalIgnoreCase):
                Slot(ptr.Target).InterfaceIndex = interfaceIndex;
                break;

            case SrvRecord srv when underService:
            {
                Pending slot = Slot(srv.Name);
                if (!string.Equals(slot.Host, srv.Target, StringComparison.OrdinalIgnoreCase))
                    slot.Address = null;
                slot.Host = srv.Target;
                slot.Port = srv.Port;
                slot.InterfaceIndex = interfaceIndex;
                break;
            }

            case TxtRecord txt when underService:
            {
                Pending slot = Slot(txt.Name);

                if (txt.Entries.TryGetValue("flags", out string? raw) && int.TryParse(raw, out int flags))
                    slot.Flags = (AirDropReceiverFlags)flags;

                break;
            }

            case AddressRecord address:
            {
                if (_link is not null)
                {
                    if (_earlyAddresses.Count >= 64 && !_earlyAddresses.ContainsKey(address.Name))
                        _earlyAddresses.Remove(_earlyAddresses.MinBy(pair => pair.Value.Until).Key);
                    _earlyAddresses[address.Name] = (address.Address,
                        _clock.GetUtcNow().AddSeconds(Math.Min(5u, address.Ttl)));
                }
                // Address records name a host, not a service instance, so they attach to
                // every pending peer whose SRV pointed at that host.
                foreach (Pending slot in _pending.Values)
                {
                    if (!string.Equals(slot.Host, address.Name, StringComparison.OrdinalIgnoreCase)) continue;

                    // Prefer link-local IPv6, which is what AirDrop actually uses.
                    if (_link is not null || slot.Address is null
                        || (address.Address.IsIPv6LinkLocal && !slot.Address.IsIPv6LinkLocal))
                    {
                        slot.Address = address.Address;
                        slot.InterfaceIndex = interfaceIndex;
                    }
                }

                break;
            }
        }
    }

    private Pending Slot(string instance)
    {
        if (!_pending.TryGetValue(instance, out Pending? slot))
            _pending[instance] = slot = new Pending();

        return slot;
    }

    private List<AirDropPeer> Complete()
    {
        var ready = new List<AirDropPeer>();

        foreach (var (instance, slot) in _pending)
        {
            // Prefer an address from this packet over a previously cached one.
            if (_link is not null && slot.Address is null && slot.Host is not null
                && _earlyAddresses.TryGetValue(slot.Host, out var early)
                && early.Until > _clock.GetUtcNow()) slot.Address = early.Address;
            if (slot.Address is null || slot.Port == 0) continue;

            string display = instance.EndsWith(AirDropServiceRecord.ServiceType, StringComparison.OrdinalIgnoreCase)
                ? instance[..^(AirDropServiceRecord.ServiceType.Length + 1)]
                : instance;

            // Never report ourselves. Advertising and browsing share a link, so our own
            // announcements come back to us, and offering to send someone their own
            // files is just wrong.
            if (OwnInstance is not null && display.Equals(OwnInstance, StringComparison.OrdinalIgnoreCase))
                continue;

            IPAddress address = slot.Address;

            // A link-local address is meaningless without the interface it belongs to.
            if (address.IsIPv6LinkLocal)
                address = new IPAddress(address.GetAddressBytes(), slot.InterfaceIndex);

            var endpoint = new IPEndPoint(address, slot.Port);
            if (slot.Reported is not null && (_link is null || slot.Reported.Equals(endpoint))) continue;
            slot.Reported = endpoint;
            ready.Add(new AirDropPeer(display, endpoint, slot.Flags, _transportName));
        }

        return ready;
    }
}
