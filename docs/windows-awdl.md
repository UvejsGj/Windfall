# Windfall for Windows · AWDL preview

**Requires a separately provisioned AWDL radio.** Stock Windows Wi-Fi, Bluetooth
and an ordinary VPN adapter cannot supply the missing Apple wireless link.
This build has passed local tests. A transfer between this build and a real
iPhone has yet to be demonstrated.

## Check first

Use Windows x64 with the .NET 8 Desktop Runtime. No administrator privileges
are needed for Windfall. In the binary package, extract the ZIP before starting
**Check AirDrop.cmd**. In a source checkout use the commands below.

```powershell
dotnet build -c Release
dotnet test -c Release
dotnet run --project src/Windfall.Cli -- check-radio
dotnet run --project src/Windfall.Cli -- check-awdl
```

`check-radio` reads Windows' Secure Boot report, Ethernet gateway presence,
two service registrations and the local link. It never contacts a service,
wakes a radio, lists network names or tests internet access. A service entry
doesn't prove a driver is signed, running or compatible. An unreadable setting
appears as `unknown`. Exit code 0 means only that a usable local `awdl0` was
found. Exit code 1 means the check couldn't confirm that link.

`check-awdl` examines only the link. If it reports that `awdl0` is missing,
stop here. Ordinary Intel Wi-Fi is expected to return this result. No Windows
setting in Windfall can make that adapter speak AWDL by itself. Renaming an
interface does not create an AWDL radio.

## Windows provider review

For the Intel AX211 (`8086:7A70`, subsystem `00948086`, revision `11`),
we couldn't verify a Microsoft-signed physical AWDL provider that keeps
Secure Boot enabled and requires no new certificate trust. This review
compares source and publisher documentation. No installer, catalog or
driver binary was evaluated on the PC.

| Candidate | What the evidence supports | Decision for this PC |
| --- | --- | --- |
| [NekoDrop](https://github.com/zheznanohana/nekodrop/blob/main/docs/CARDS.md) | Users report two-way transfers on the AX211 family. Its [architecture](https://github.com/zheznanohana/nekodrop/blob/main/docs/ARCHITECTURE.md) describes Secure Boot support using a user-mode radio and a register proxy. | Closest match. The [v3.5.4 signing policy](https://github.com/zheznanohana/nekodrop/blob/v3.5.4/docs/CODE-SIGNING.md) describes a test certificate for the installer. [Setup](https://github.com/zheznanohana/nekodrop/blob/v3.5.4/docs/USAGE.md) creates and trusts a separate local certificate for the proxy, installs a service and changes firewall rules. Leave uninstalled. |
| [AirDrop for Windows](https://github.com/21Suspect/AirDrop-for-Windows) | Lists the exact AX211 variant. | Requires Test Mode and disabling Secure Boot. Excluded. |
| [WinAWDL](https://github.com/raph559/winawdl) | Targets the Realtek RTL8852CE. | Different chipset. |
| [Wintun](https://www.wintun.net/) | Supplies signed software for a virtual IP interface. | Still needs a physical radio and AWDL implementation. |
| [Npcap](https://npcap.com/guide/npcap-users-guide.html) | Raw Wi-Fi capture depends on adapter and driver support. [Monitor mode can disconnect Wi-Fi](https://npcap.com/guide/npcap-devguide.html). | No verified AX211 AWDL link or channel control. Leave Wi-Fi alone. |

Before a hardware trial, check the exact package's catalog, signer, supported
device IDs and recovery procedure. [Windows driver signing requirements](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/windows-driver-signing-tutorial)
depend on the driver type. A signed installer alone doesn't establish the
trust of the radio driver inside it. Recheck both if a provider updates.

## Attach to an existing radio

With a trusted provider already exposing `awdl0`, use **Windfall AirDrop.cmd**.
This is the preferred test mode. It leaves the provider in charge of its own
lifetime. Windfall uses IPv6 link-local addresses for mDNS and TCP and does not
switch to another interface if this one goes away. It listens on TCP 8770 and
joins UDP 5353. Close any other receiver using the same port. Avoid simultaneous
receivers with the same display name.

```powershell
dotnet run --project src/Windfall.App -- --awdl
# For command-line testing, run one of the following instead of the desktop app.
dotnet run --project src/Windfall.Cli -- browse --awdl
dotnet run --project src/Windfall.Cli -- receive --awdl
dotnet run --project src/Windfall.Cli -- send --awdl --to <peer> <file>
```

Opening the app without arguments retains the original LAN mode. It does not
activate an AirDrop radio. The original CLI `--bridge` option is still available.

## First transfer

1. Keep the iPhone unlocked nearby with Wi-Fi and Bluetooth enabled. Choose
   **Everyone for 10 Minutes** in AirDrop settings. Contacts Only is unsupported.
2. In Photos, share a small, non-sensitive test picture using AirDrop. Choose the
   PC, check the filename and sender, then approve in Windfall. Check the result
   in `Downloads\Windfall`. A sender name alone does not verify identity.
3. To send back, choose a file in Windfall. The GUI attempts a five-second
   Bluetooth wake with empty contact fields. The CLI does not send a Bluetooth
   wake. If discovery stalls, open the AirDrop sheet on the phone. Select the
   phone in Windfall and accept on the iPhone. Check that the file opens.
4. Test a decline and confirm that no file appears. Close Windfall, check normal
   Wi-Fi and repeat after sleep before relying on this for everyday use.

AirDrop uses self-signed TLS in this implementation. The other party's identity
is unverified. Stay present, approve only expected files and close the receiver
when finished. No iPhone app, browser, Apple ID or contact upload is involved.

## Optional On-Demand service control

The optional **Temporary radio.cmd** (`Windfall.exe --radio`) is strictly for a
previously configured, trusted NekoDrop service. It can interrupt Internet access
for the entire session. Keep a separate working connection and an offline Intel
driver copy available before hardware testing. Do not disable Secure Boot or
install an untrusted driver for this preview.

Windfall checks the local service pipe owner, asks for confirmation and requires
an idle provider configured for On-Demand mode. It asks the service to wake the
radio, waits up to 35 seconds for the interface and keeps the session active.
Starting an already active or concurrent radio is refused. For concurrent Wi-Fi,
use an existing link with `--awdl`. Windfall never configures concurrent mode.

Windfall refuses to wake a provider that reports a retained Wi-Fi station,
a radio trial or a receive fault. It remembers the first reported hardware ID
and checks it again during startup, keepalive and shutdown. If the provider
reports a receive fault while running, Windfall ends the session. If the
mode changes, the provider starts a trial or the known ID changes or disappears,
Windfall withholds further control commands. Check the provider directly.
Older providers may omit the ID and health fields. An ID identifies a model
and cannot distinguish two identical adapters.

Closing the app or failing startup after a wake request normally triggers
a stop request after a fresh status check. The service owns driver restoration.
Its off state does not prove that
Wi-Fi reconnected. The service has no exclusive per-client lease. Use a single
radio controller during a test. A crash, service restart or power loss can
interrupt cleanup. The service protocol is version-dependent and has been
tested with simulated responses only.

**Recovery** — Close Windfall. If the provider is stuck in On-Demand mode,
use **Stop radio.cmd** or `windfall radio-stop` and confirm with `STOP`. This
requests a service-wide stop and can interrupt an active transfer. If the
service cannot respond, use its own restore function. On NekoDrop this is
**nekodrop - restore Windows Wi-Fi** in Start. Check Wi-Fi separately.
Windfall does not install, remove or force any drivers, trust a certificate,
add firewall rules, store passwords or change boot settings.

## Implementation and evidence

The Windows app and CLI use Windfall's own discovery, TLS, consent, archive
and transfer code. The radio can be supplied by any compatible Windows adapter
exposing an active `awdl0` with multicast and link-local IPv6. The optional
control client uses the service's local JSON protocol over a named pipe.
No third-party executable, service, firmware or driver is included.

The local tests cover address selection, mDNS record order, interface and
scope filtering, IPv6 socket setup, loopback data, protocol transfers, consent,
timeouts and the radio lifecycle against a simulated provider. Actual Bluetooth
reception, Wi-Fi coexistence, real driver recovery and real iPhone transfers
remain unverified.

See the provider's [architecture](https://github.com/zheznanohana/nekodrop/blob/main/docs/ARCHITECTURE.md),
[adapter reports](https://github.com/zheznanohana/nekodrop/blob/main/docs/CARDS.md),
[signing policy](https://github.com/zheznanohana/nekodrop/blob/main/docs/CODE-SIGNING.md)
and [service implementation](https://github.com/zheznanohana/nekodrop/blob/main/rust/crates/nekodrop-service/src/supervisor.rs).
