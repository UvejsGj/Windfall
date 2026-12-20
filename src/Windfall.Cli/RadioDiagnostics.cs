using System.Net.NetworkInformation;
using System.Runtime.Versioning;
using System.Security;
using Microsoft.Win32;
using Windfall.Protocol.Discovery;

namespace Windfall.Cli;

// No service connection, network probes, driver loading or privilege requests.
internal sealed record RadioDiagnostics(bool? SecureBoot, bool? EthernetGateway,
    bool? NekoDrop, bool? Wintun, bool? LinkReady)
{
    [SupportedOSPlatform("windows")]
    internal static RadioDiagnostics Read()
    {
        static bool Registered(string service)
        {
            using var key = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Services\" + service);
            return key != null;
        }

        return new RadioDiagnostics(
            Probe(() => Registry.GetValue(@"HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\SecureBoot\State",
                "UEFISecureBootEnabled", null) switch { 1 => true, 0 => false, _ => null }),
            Probe(() => NetworkInterface.GetAllNetworkInterfaces().Any(n =>
                n.OperationalStatus == OperationalStatus.Up &&
                n.NetworkInterfaceType is NetworkInterfaceType.Ethernet or NetworkInterfaceType.GigabitEthernet
                    or NetworkInterfaceType.FastEthernetFx or NetworkInterfaceType.FastEthernetT &&
                n.GetIPProperties().GatewayAddresses.Count > 0)),
            Probe(() => Registered("NekoDropService")),
            Probe(() => Registered("Wintun")),
            Probe(() =>
            {
                try { InfraWifiTransport.CheckAwdl(); return true; }
                catch (InvalidOperationException) { return false; }
            }));
    }

    internal static bool? Probe(Func<bool?> read)
    {
        try { return read(); }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or SecurityException
                                  or NetworkInformationException or NotSupportedException) { return null; }
    }

    internal int Print(TextWriter output)
    {
        static string Result(bool? value) => value switch { true => "yes", false => "no", null => "unknown" };
        output.WriteLine("Windows radio check (read-only)");
        output.WriteLine($"Secure Boot enabled (Windows report)    {Result(SecureBoot)}");
        output.WriteLine($"Ethernet interface up with a gateway  {Result(EthernetGateway)}");
        output.WriteLine($"NekoDrop service registered           {Result(NekoDrop)}");
        output.WriteLine($"Wintun virtual driver registered      {Result(Wintun)}");
        output.WriteLine($"awdl0 up with usable IPv6             {Result(LinkReady)}");
        output.WriteLine("This check cannot verify driver signatures, internet access or a nearby phone.");
        if (LinkReady == true)
        {
            output.WriteLine("If you trust the running provider, attach with --awdl.");
            return 0;
        }
        output.WriteLine("Keep the existing Wi-Fi driver and Secure Boot settings. Wintun alone cannot provide AirDrop.");
        if (NekoDrop == true) output.WriteLine("Service registration alone cannot confirm a working radio.");
        return 1;
    }
}
