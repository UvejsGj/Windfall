<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/banner-dark.png">
  <img src="assets/banner-light.png" width="100%" alt="Windfall. AirDrop for Windows and Linux, rebuilt from the bytes up.">
</picture>

# Windfall

**Send files between an iPhone and a Windows PC using Safari.** This branch
serves a local web page on the PC. The iPhone needs no extra app, and the PC
needs no special Wi-Fi adapter. Open the link with the camera's QR scanner.
Transfers use Safari, so the PC won’t appear in the iPhone’s AirDrop list.

## Transfer a file

1. Connect both devices to the same trusted local network. Keep the QR code
   private. The link contains an access token and the page uses unencrypted HTTP.
2. On Windows with the .NET 8 SDK, run `dotnet run --project src/WinDrop.App`
   from this branch. The projects here use Windfall's original name, WinDrop.
3. To offer files from the PC, select them in the app. Click the phone button
   in the header, scan the QR code with the iPhone camera and open it in Safari.
4. Download the offered files or upload a file from the phone. Check the request
   on the PC before accepting it. Close the app when you're finished.

For a terminal session, run `dotnet run --project src/WinDrop.Cli -- link`.
Press **Ctrl+C** to stop it. See the [phone page guide](docs/phone-page.md)
for connection troubleshooting and the security model.

## Branches

| Branch | Use it for | What has been tested |
|---|---|---|
| [`main`](https://github.com/UvejsGj/Windfall/tree/main) | Core protocol, Windows app and CLI | Ordinary Windows Wi-Fi supports LAN peers. Native iPhone discovery needs an AWDL radio. |
| [`linux`](https://github.com/UvejsGj/Windfall/tree/linux) | AirDrop with Linux and OWL | Real iPhone → Linux transfers succeeded intermittently. The reverse direction is unverified. |
| `phone-page` (this branch) | QR code and Safari over a trusted local network | A real iPhone sent and received files through the browser. |
| [`codex/archer-t2u`](https://github.com/UvejsGj/Windfall/tree/codex/archer-t2u) | Windows AWDL preview with an Archer T2U or an existing `awdl0` | The tester confirmed ten Windows sends in one Preview 7 session. All ten returns matched their source files. |

## Status

| Milestone | State |
|---|---|
| 0. Capture Apple's Continuity BLE beacon | **done** — captured on iOS 26.6, contact-hash field confirmed |
| 1. Repo scaffold + transport seam | **done** |
| 2. Binary plist (`bplist00`) encode/decode | **done** — differentially checked against Python `plistlib` |
| 3. Self-signed TLS + minimal HTTP/1.1 | **done** |
| 4. Discover → Ask → Upload state machine | **done** — verified against opendrop, an independent implementation |
| 5. DVZip compression + CPIO `newc` archive | **done** — CPIO checked against bsdtar/libarchive |
| 6. Reaching an iPhone over AirDrop | **working, slowly and intermittently** — real iPhones on iOS 26.6, 27.0 and 27.0.1 have AirDropped files to Windfall, arriving intact. Over Linux + OWL, at 12–27 KB/s and roughly one transfer in three in recent sessions, on the hardware tested. See [where it stands](#where-it-stands-with-an-iphone) |
| 7. The phone page: iPhone ↔ Windows over ordinary Wi-Fi, not AirDrop | **working with a real iPhone**: on iOS 27.0.1 the camera read the code, one photo and then five in one send arrived intact on plain Windows, a decline reached the phone as "Declined", and five images and a video downloaded from the PC to the phone. No Linux and no extra hardware. See [phone-page.md](docs/phone-page.md) |

Run `dotnet test` on Windows to check this branch. The automated suite does not test a physical iPhone.

## The one thing to understand first

Windfall uses Apple Wireless Direct Link (AWDL) for nearby AirDrop discovery
and file transfer. Bluetooth can wake a nearby peer. The Wi-Fi radio must
still provide the AWDL link. Sharing a router alone is enough for the
[Safari phone page](https://github.com/UvejsGj/Windfall/tree/phone-page). AirDrop requires a separate setup.

In the recorded iPhone tests, [OWL](https://github.com/seemoo-lab/owl) provided
the Linux interface `awdl0`. See [the transport decision](docs/adr-001-transport-selection.md)
for the original design and [the Windows preview](https://github.com/UvejsGj/Windfall/tree/codex/archer-t2u) for the USB work.

## Where it stands with an iPhone

An iPhone has sent files to Windfall's receiver running on Linux, with
[OWL](https://github.com/seemoo-lab/owl) providing `awdl0`. Photos arrived byte-for-byte
intact on iOS 26.6, 27.0 and 27.0.1: one image, several images in one share, and PNGs
whose upload mixed compressed and stored DVZip blocks. The log of every session is in
[protocol-notes.md](docs/protocol-notes.md).

| | |
|---|---|
| iPhone → Windfall on Linux | **works**, verified on real devices. A share arrives whole or not at all; a failed one leaves nothing behind |
| Reliability | **about one transfer in three** recently: 3 of 10 in session 10, none of 17 at another place in sessions 11–12, then 3 of 10 there in session 13. Every recent success finished within about 15 s, and whether small files fare better is the open question |
| AirDrop from Windfall → iPhone | The tester received ten small text files on an iPhone from Windows using Preview 7 and an Archer T2U on 15 December 2026. Linux sending remains unverified. |
| Speed | **12–27 KB/s** in recent sessions on the one card tested (Intel AX211), 15–40 KB/s earlier. A 200 KB photo takes ~15 s, a 2.5 MB one ~100 s. Largest to arrive: 3.6 MB as one file, 6.4 MB as a four-photo share (267 s). ~25 MB fails |
| Phone setting | **Everyone for 10 Minutes** only. Contacts Only requires an Apple-issued identity, which a non-Apple device cannot hold |
| Windows AirDrop | The [Windows preview](https://github.com/UvejsGj/Windfall/tree/codex/archer-t2u) received a photo from an iPhone on 14 December 2026 and sent a text file to it on 15 December. Both tests used a dedicated Archer T2U (`2357:011F`) with WinUSB. No iPhone app or Linux bridge was needed. See the [repeat tests](https://github.com/UvejsGj/Windfall/blob/codex/archer-t2u/docs/archer.md) for results on that adapter. Other adapters remain untested. |

**The speed is the radio, not the protocol, and that is measured.** The AX211 can only
run plain monitor mode, not *active* monitor mode, so it never acknowledges the frames the
phone sends it. The phone takes every frame as lost and sends it again until its retry
limit. Six captures in session 10 all showed the same thing: 86% of the phone's frames to
us were resends, and each frame went out about seven times. Nine sessions of software and
configuration changes could not move the rate, because none of them could make this card
acknowledge. The record of what was tried and why each failed is in the notes.

The fix is an adapter whose Linux driver supports active monitor mode, typically MediaTek
on the `mt76` driver. [bridge-hardware-setup.md](docs/bridge-hardware-setup.md) has the
criterion and a one-line test for any card.

## Running it

```
dotnet build
dotnet run --project src/WinDrop.App              # the GUI
dotnet run --project src/WinDrop.Cli -- receive
dotnet run --project src/WinDrop.Cli -- send path\to\file.jpg
dotnet run --project src/WinDrop.Cli -- browse
dotnet run --project src/WinDrop.Cli -- link       # the phone page
```

`receive` takes `--dir <path>`, `--yes` (skip the consent prompt — it is the only real
security boundary in the protocol, so only for scripted testing) and `--no-early-ask`.

**Early-ask is on by default.** Over AWDL the `/Ask` request is slow, mostly the preview
image iOS attaches, and iOS gives up on it before a normal answer arrives, reporting a
decline. So the receiver answers `/Ask` first and asks the person afterwards. The upload
is not read until they say yes, so an unapproved sender gets no more than the `/Ask` body
it already had to send. A "no" is answered the moment the upload starts, without reading
any of it. `--no-early-ask` restores the classic order.

**Default LAN mode on Windows** reaches another Windfall instance, opendrop, or a Mac started
with `defaults write com.apple.NetworkBrowser BrowseAllInterfaces -bool true`.

**The phone page** reaches any phone on the same Wi-Fi, an iPhone included. In the app,
the phone button in the header shows a QR code; `link` prints one in the terminal. The
phone opens the page in its browser to send files to the PC, which asks before saving
anything, and to download files the PC offers. It uses plain HTTP with a secret token in
the address, so it is meant for trusted networks; [phone-page.md](docs/phone-page.md) has
the reasoning, the security model and what is still untested.

**AirDrop with an iPhone** has been demonstrated from iPhone to Linux using
[OWL](https://github.com/seemoo-lab/owl). See the [Linux setup](https://github.com/UvejsGj/Windfall/tree/linux#running-it-on-linux)
and [hardware notes](docs/bridge-hardware-setup.md).

### Bridge transport

Getting the hardware working is written up in
[bridge-hardware-setup.md](docs/bridge-hardware-setup.md) — including the finding that
WSL2 already ships `vhci-hcd`, `cfg80211` and `mac80211`, so a USB adapter can be
passed into WSL and only one driver module needs building. No second machine.

When the hardware exists, `--bridge <host>` routes everything through a Linux box
running OWL:

```powershell
dotnet run --project src\WinDrop.Cli -- receive --bridge 192.168.1.50
dotnet run --project src\WinDrop.Cli -- send --bridge 192.168.1.50 photo.jpg
```

On that box:

```bash
sudo ./tools/windrop-bridge.py --interface awdl0
```

The bridge relays mDNS datagrams and pipes TCP. It parses no property lists, holds no
keys and terminates no TLS — every protocol decision stays in the Windows process, so a
compromised bridge still cannot read a transfer.

**What is verified.** Both directions of the relay, end to end, against the real daemon
run over an ordinary interface (`--interface eth0`), including an inbound transfer
driven by opendrop. **Since settled by the field sessions:** `awdl0` behaves like an
ordinary interface to a socket, and a current iPhone does talk to a non-Apple peer, which
the ADR-001 addendum had doubted. **Still not verified:** the bridge itself over `awdl0`,
since every iPhone transfer so far used the CLI directly on the Linux machine. Also
whether OWL holds a link long enough for large files, which on this hardware it does not.

### Building a standalone app

```powershell
dotnet publish src\WinDrop.App -c Release -r win-x64 --self-contained false -p:PublishSingleFile=true -o publish
```

Produces a single `publish\WinDrop.exe` of about half a megabyte, which needs the .NET 8
runtime present. Pass `--self-contained true` instead to get a ~150 MB executable that
runs on a machine with no .NET installed.

The icon is generated rather than committed as an opaque binary:

```powershell
.\tools\make-icon.ps1
```

### Milestone 0 tools

```
dotnet run --project src/WinDrop.Tools.ContinuitySniffer -- --seconds 30
dotnet run --project src/WinDrop.Tools.ContactHash -- --observed 1A2B,3C4D <identifier>
```

The sniffer captures Apple Continuity BLE advertisements to `captures/*.jsonl`; open a
share sheet on an iPhone and tap AirDrop while it runs. `contact-hash` tests whether a
contact identifier reproduces a hash prefix seen in a beacon — it runs entirely locally
and prints only digest prefixes, so an identifier never has to leave the machine.

## Windows development environment

Use the .NET 8 SDK. Keep Smart App Control, Secure Boot and driver signature
checks enabled. If application control blocks a local build, use a trusted
build or a separate development environment.

Python 3.12 is only needed to regenerate the committed binary plist fixtures.

## Layout

```
src/WinDrop.Protocol/
  Plist/          bplist00 reader and writer
  Http/           minimal HTTP/1.1 client and server over one owned connection
  Tls/            self-signed certificates and the no-validation TLS setup
  Archive/        CPIO newc reader and writer
  Compression/    DVZip chunked zlib, gzip fallback
  Dns/            DNS wire format for mDNS
  Discovery/      ITransport seam, mDNS, the infra-Wi-Fi and bridge transports
  Web/            the phone page: its server, form parser, QR encoder and the page itself
  AirDrop*.cs     the Discover/Ask/Upload state machine, both halves
  IncomingFiles.cs  staging, so a transfer lands all or nothing
  PeerText.cs     peer text made safe to show, and the rules for safe saved names
  PreviewImage.cs which preview bytes may reach an image decoder
src/WinDrop.App/                    WPF desktop app, AirDrop-styled
src/WinDrop.Cli/                    send / receive / browse
src/WinDrop.Tools.ContinuitySniffer/  milestone 0 BLE capture
src/WinDrop.Tools.ContactHash/        local contact-hash probe
tools/windrop-bridge.py             the Linux-side AWDL relay daemon
tools/owl-session.sh                brings OWL up for a field session on Kali, and logs it
tools/retry-capture.sh              counts the phone's resent frames during a transfer
tools/plist_oracle.py               plistlib fixtures and differential oracle
assets/                             the README banner
docs/                               ADRs and reverse-engineering notes
```

## On testing

Layers are checked against implementations we did not write, because a codec can be
wrong in a way that round-trips through itself perfectly:

- **bplist** — fixtures generated by Python `plistlib`, and `plistlib` reads back what
  our writer emits.
- **CPIO** — bsdtar/libarchive extracts our archives, and we read archives it produces,
  in both the newc and odc variants. (Trap: `tar --format cpio` means *odc*, magic
  `070707`. We write *newc*, `070701`; use `--format newc` to compare against ours.)
- **mDNS** — python-zeroconf discovers and fully resolves our service: PTR, SRV, TXT and
  both address families (`tools/mdns_browse.py`).
- **The Continuity beacon** — captured from a real iPhone, not taken from a write-up.
- **The QR encoder** — checked against values published with the standard (Reed-Solomon
  codewords, format and version bits, capacities, alignment positions), then read back by a
  test reader written from the standard's description of the layout, not the encoder's
  code. Then the real check: an iPhone camera reads the codes the app draws.
- **The full stack, both directions** — real transfers to and from **opendrop**, an
  independent implementation of the same protocol, byte-identical each way. Sending
  exercises our writers; receiving exercises our readers, and found two real bugs.
  Together they cover the bplist writer and reader, cpio in both variants, gzip in both
  directions, the state machine on both sides, and TLS as client and as server.

- **DVZip and the receive path, against Apple itself** — no third-party implementation of
  DVZip exists (opendrop only ever speaks gzip), so real iPhone uploads were the only
  possible check. They decoded intact, and they are how the stored-block flag was found.

opendrop is a reimplementation, so a shared misreading of Apple would pass it unnoticed.
Real iPhones have sent files to Windfall on Linux and Windows. A tester also
opened a text file sent by the Windows Archer preview on an iPhone and
verified the code inside. Sending from Linux still needs a live test.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md). Results from real Apple devices are especially
welcome, working or not; there is an issue template for them. Report security problems
privately, as [SECURITY.md](SECURITY.md) describes, not in a public issue.
