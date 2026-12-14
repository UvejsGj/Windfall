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
dotnet run --project src/Windfall.Cli -- check-awdl
```

The check only examines network interfaces. If it reports that `awdl0` is missing,
stop here. Ordinary Intel Wi-Fi is expected to return this result. No Windows
setting in Windfall can make that adapter speak AWDL by itself. Renaming an
interface does not create an AWDL radio.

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

Closing the app or failing startup after the wake request triggers a stop
request. The service owns driver restoration. Its off state does not prove that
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
[adapter reports](https://github.com/zheznanohana/nekodrop/blob/main/docs/COMPATIBILITY.md),
[signing policy](https://github.com/zheznanohana/nekodrop/blob/main/docs/CODE-SIGNING.md)
and [service implementation](https://github.com/zheznanohana/nekodrop/blob/main/rust/crates/nekodrop-service/src/supervisor.rs).
