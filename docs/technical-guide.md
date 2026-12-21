# Windfall technical guide

[Back to the quick start](../README.md) · Branch `codex/archer-t2u`

[Build the Archer preview](#run-the-simulation-first) · [Driver setup and recovery](archer.md) · [Existing AWDL interface](windows-awdl.md) · [Windows test results](#windows-preview-results) · [Commands](#running-it) · [Radio requirements](#radio-requirements) · [iPhone tests](#where-it-stands-with-an-iphone) · [Code layout](#layout) · [Testing](#on-testing)

Run commands from the repository root unless a step specifies another folder.

## Archer T2U on Windows

For a prebuilt copy, follow the [Archer setup and recovery guide](archer.md). To build from source, choose **Code → Download ZIP** on the [Archer branch](https://github.com/UvejsGj/Windfall/tree/codex/archer-t2u), extract the files and open PowerShell in the folder containing `Windfall.sln`. Install Git as well as the tools below.

### Run the simulation first

Use the .NET 8 SDK, Rust with the MSVC toolchain and the Windows SDK. Run these
PowerShell commands from the root of the `codex/archer-t2u` checkout. They build
the [separate GPL-2.0 radio helper](archer.md) in a sibling directory.
The simulation uses no physical radio and changes no drivers.

```powershell
dotnet test Windfall.sln -c Release
$patch = (Resolve-Path .\docs\archer-radio.patch).Path
# Keep the embedded patch in LF format on Windows. This setting is local to the clone.
git clone -c core.autocrlf=false https://github.com/khy1414khy/WinDrop.git ..\Windfall-radio
git -C ..\Windfall-radio checkout --detach 45a25904e599caec3cc8c39058e9fcad154f018f
git -C ..\Windfall-radio apply --check $patch
if ($LASTEXITCODE) { throw 'Radio patch check failed' }
git -C ..\Windfall-radio apply $patch
if ($LASTEXITCODE) { throw 'Radio patch failed' }
# The local copy of smoltcp is already patched in Radio-source.zip.
# For a fresh checkout, verify the crate against its original Cargo.lock hash.
$crate = '..\Windfall-radio\smoltcp-0.12.0.crate'
Invoke-WebRequest 'https://static.crates.io/crates/smoltcp/smoltcp-0.12.0.crate' -OutFile $crate
if ((Get-FileHash $crate -Algorithm SHA256).Hash -ne 'dad095989c1533c1c266d9b1e8d70a1329dd3723c3edac6d03bbd67e7bf6f4bb') {
    throw 'Unexpected smoltcp source. Stop here.'
}
tar.exe -xf $crate -C ..\Windfall-radio
if ($LASTEXITCODE) { throw 'Extraction failed' }
git -C ..\Windfall-radio apply --directory=smoltcp-0.12.0 windfall-tcp.patch
if ($LASTEXITCODE) { throw 'TCP patch failed' }
cargo build --manifest-path ..\Windfall-radio\Cargo.toml --release --locked --bin windfall-t2u --bin ArcherSetup
$radio = (Resolve-Path ..\Windfall-radio\target\release\windfall-t2u.exe).Path
dotnet run --project tests/Windfall.UsbCheck -c Release -- $radio
```

Expect four PASS messages for interruption, decline, a small file and a
two-file round trip. The helper and Windfall must come from the same build.
To check repeated transfers, use the following command. Expect 13 PASS
messages including ten round trips without restarting the virtual radios.

```powershell
dotnet run --project tests/Windfall.UsbCheck -c Release -- $radio --rounds 10
```

**Test large transfers.cmd** uses 10, 50 and 100 MiB random files.
**Test 1 GiB.cmd** uses 100 MiB, 500 MiB and 1 GiB. The latter needs at
least 6 GiB free on the temporary drive. Each run tests a broken stream
and a missing final response, rediscovers the peer, then sends each file
with a small companion to the independent Rust endpoint. The return trip
uses a separate connection. Both SHA-256 digests must match. Expect eight
PASS lines per run. The Cargo command tests packet loss in virtual time.

```powershell
dotnet run --project tests/Windfall.UsbCheck -c Release -- $radio --large
dotnet run --project tests/Windfall.UsbCheck -c Release -- $radio --stress
cargo test --manifest-path ..\Windfall-radio\Cargo.toml --locked --release -p airdrop-stack --lib bridge_upload_ -- --nocapture
```

Run `& $radio --probe` to inspect an attached Archer. A result of
`"ready":false` is expected with the stock Wi-Fi driver. For a read-only
check of both driver choices and link state, run
`..\Windfall-radio\target\release\ArcherSetup.exe --check`.
See the [test and recovery guide](archer.md) before changing drivers.

### Before testing the physical adapter

**Switching the Archer to WinUSB removes its normal Wi-Fi connection until
you restore the driver, even across reboots.** Keep internet access on a
different adapter. This build targets a single Archer with ID `2357:011F`.
Other revisions with the same product name may use different hardware.

The separate `ArcherSetup.exe` has a read-only `--check` mode. Review its
[source](archer-radio.patch) before any privileged operation. Changing
drivers requires administrator access and an interactive confirmation.
`USB` selects Microsoft WinUSB. To return to Wi-Fi, close Windfall, run
the setup tool again and enter `RESTORE`. Confirm the original
`netrtwlanu.inf` driver with `--check`. Keep Windows security protections on.

After WinUSB access has been confirmed, use a normal PowerShell session.
Set `$radio` as above and close other copies of Windfall. The first command
starts and calibrates the Archer, then exits before discovery. Continue
only if it reports `calibrated`.

```powershell
& $radio --radio-check
if ($LASTEXITCODE -ne 0) { throw "Archer calibration failed" }
dotnet publish src/Windfall.App -c Release -o .\publish\t2u
Copy-Item -LiteralPath $radio -Destination .\publish\t2u
.\publish\t2u\Windfall.exe --t2u
```

**Receive a photo on Windows.** Open **Share → AirDrop** on the iPhone with
a non-sensitive photo. If the PC appears, select it, verify the request on
Windows and check the received file in `Downloads\Windfall`. Only accept
requests you expect.

**Send a test file to the iPhone.** Turn on Bluetooth on the PC. Keep the
phone unlocked with Wi-Fi and Bluetooth on and choose **Everyone for 10
Minutes** in AirDrop. Choose the file in Windfall. Press **F5** to retry
discovery without choosing the file again. Check the recipient before
confirming on the PC, then accept the file on the iPhone. Restore your
usual AirDrop visibility afterwards. See the [discovery messages](archer.md#sending-from-windows).

The USB helper has its own network stack. The separate `--awdl` option uses
an existing Windows `awdl0` interface. The `check-awdl` command checks that
interface only. For CLI use, place the helper beside the CLI executable
and add `--t2u` to `browse`, `receive` or `send`. The USB receiver uses port
8770. Choose one transport per run and keep consent prompts enabled.

## Running it

```
dotnet build
dotnet run --project src/Windfall.Cli -- check-awdl
dotnet run --project src/Windfall.App -- --awdl   # an active AWDL provider is required
dotnet run --project src/Windfall.App              # the GUI
dotnet run --project src/Windfall.Cli -- receive
dotnet run --project src/Windfall.Cli -- send path\to\file.jpg
dotnet run --project src/Windfall.Cli -- browse
```

`receive` accepts `--dir <path>` and `--no-early-ask`. Both `--awdl` and `--t2u`
reject `--yes` so incoming transfers require approval.

**Early-ask is on by default.** Over AWDL the `/Ask` request is slow, mostly the preview
image iOS attaches, and iOS gives up on it before a normal answer arrives, reporting a
decline. So the receiver answers `/Ask` first and asks the person afterwards. The upload
is not read until they say yes, so an unapproved sender gets no more than the `/Ask` body
it already had to send. A "no" is answered the moment the upload starts, without reading
any of it. `--no-early-ask` restores the classic order.

**Default LAN mode on Windows** reaches another Windfall instance, opendrop, or a Mac started
with `defaults write com.apple.NetworkBrowser BrowseAllInterfaces -bool true`.

**Linux AirDrop support** has been demonstrated from iPhone to Linux using
[OWL](https://github.com/seemoo-lab/owl). See the [Linux setup](https://github.com/UvejsGj/Windfall/blob/linux/docs/technical-guide.md#running-it-on-linux)
and [hardware notes](bridge-hardware-setup.md).

### Bridge transport

Getting the hardware working is written up in
[bridge-hardware-setup.md](bridge-hardware-setup.md) — including the finding that
WSL2 already ships `vhci-hcd`, `cfg80211` and `mac80211`, so a USB adapter can be
passed into WSL and only one driver module needs building. No second machine.

When the hardware exists, `--bridge <host>` routes everything through a Linux box
running OWL:

```powershell
dotnet run --project src\Windfall.Cli -- receive --bridge 192.168.1.50
dotnet run --project src\Windfall.Cli -- send --bridge 192.168.1.50 photo.jpg
```

On that box:

```bash
sudo ./tools/windfall-bridge.py --interface awdl0
```

The bridge relays mDNS datagrams and pipes TCP. It parses no property lists, holds no
keys and terminates no TLS — every protocol decision stays in the Windows process, so a
compromised bridge still cannot read a transfer.

**What is verified.** Both directions of the relay, end to end, against the real daemon
run over an ordinary interface (`--interface eth0`), including an inbound transfer
driven by opendrop. **Since settled by the field sessions:** `awdl0` behaves like an
ordinary interface to a socket, and a current iPhone does talk to a non-Apple peer, which
the ADR-001 addendum had doubted. **Still not verified:** the bridge itself over `awdl0`,
since the Linux iPhone tests used the CLI directly on the Linux machine. On the tested hardware, OWL did not hold a link long enough for large files.

### Building a standalone app

```powershell
dotnet publish src\Windfall.App -c Release -r win-x64 --self-contained false -p:PublishSingleFile=true -o publish
```

Produces a single `publish\Windfall.exe` of about half a megabyte, which needs the .NET 8
runtime present. Pass `--self-contained true` instead to get a ~150 MB executable that
runs on a machine with no .NET installed.

The icon is generated rather than committed as an opaque binary:

```powershell
.\tools\make-icon.ps1
```

### Milestone 0 tools

```
dotnet run --project src/Windfall.Tools.ContinuitySniffer -- --seconds 30
dotnet run --project src/Windfall.Tools.ContactHash -- --observed 1A2B,3C4D <identifier>
```

The sniffer captures Apple Continuity BLE advertisements to `captures/*.jsonl`; open a
share sheet on an iPhone and tap AirDrop while it runs. `contact-hash` tests whether a
contact identifier reproduces a hash prefix seen in a beacon — it runs entirely locally
and prints only digest prefixes, so an identifier never has to leave the machine.

## Development environment

Use the .NET 8 SDK on Windows. This preview is an unsigned development build.
If Windows blocks the output with an application-control policy, leave the security
settings in place. Use a trusted build or a separate test environment.

Python 3.12 is also needed to regenerate the bplist test fixtures, but not to run the
tests — the fixtures are committed.

## Radio requirements

Windfall uses Apple Wireless Direct Link (AWDL) for nearby AirDrop discovery
and file transfer. Bluetooth can wake a nearby peer. The Wi-Fi radio must
still provide the AWDL link. Sharing a router alone is enough for the
[Safari phone page](https://github.com/UvejsGj/Windfall/tree/phone-page). AirDrop requires a separate setup.

In the recorded iPhone tests, [OWL](https://github.com/seemoo-lab/owl) provided
the Linux interface `awdl0`. See [the transport decision](adr-001-transport-selection.md)
for the original design and [the Windows preview](https://github.com/UvejsGj/Windfall/tree/codex/archer-t2u) for the USB work.

## Windows preview results

**Native AirDrop worked in both directions between Windows and an iPhone.**
On 14 December 2026, an iPhone photo reached Windows through Share → AirDrop.
On 15 December, the tester opened `Windfall-test.txt` on the iPhone and
verified the code **7M4Q** after sending it from Windows with Preview 5.
Two additional Preview 5 round trips matched byte for byte before the
third send failed. Tests used a dedicated TP-Link Archer T2U with WinUSB
alongside Intel Wi-Fi. No iPhone app or Linux bridge was needed.

**Preview 8** adds transfer timing. The Windows app reports the duration
and average speed of completed transfers. For a local CSV, run **Measure
speed.cmd** from an extracted, writable folder. See the [measurement
guide](archer.md#measuring-transfer-speed) for the timing boundaries.

Windfall refreshes the phone's address and port when you select a
file or press **F5**. It retries refused connections before the offer,
keeps the receiver certificate check across confirmation, and frees
completed connections when the radio runs out of slots. Always check the
recipient before sending. This is an experimental build.

If Windfall shows **Unconfirmed**, the PC wrote all file data but
didn't get a complete answer. Check the receiving device before
sending again. Windfall never repeats an upload on its own. If you
send again without changing the selection, the confirmation dialog
reminds you that the files may already be there.

**Live Preview 7 test, 15 December 2026.** The tester confirmed that all
ten selected 100-byte files arrived on the iPhone in one Windows session.
Windows received ten individual returns. Five were copies of one earlier
test file and five were files 06–10. All ten SHA-256 hashes matched their
respective originals, covering six distinct files. This run measured small
transfers on one setup. Other adapters still need separate tests.

| What we checked | Result |
|---|---|
| TP-Link Archer T2U, USB ID `2357:011F` | Windows switched the dedicated adapter to WinUSB. Host-side transmit and receive calibration passed. |
| Two simulated radios | A dropped upload left no files. A decline and a fresh 65,537-byte transfer both worked on the same simulated link. |
| Independent software endpoints | Preview 7 completed 50 consecutive simulated round trips. Each sent two files totaling 3,345,748 bytes in both directions. Every byte matched. |
| Windfall automated tests | Preview 9 passed 340 protocol tests and 14 Windows app tests. The Rust radio suites passed 208 tests and skipped one hardware test. |
| Physical Archer with WinUSB and an iPhone | The Windows inbox gained a photo. The tester verified the contents of the text file sent back to the phone. |

### Preview 12 connection handling and speed

When the phone finishes writing an incoming transfer, the USB helper
allows up to two seconds for Windows to finish its reply. A remote close
during an outgoing upload still stops the sender promptly. Windows runs
incoming TLS, decompression and disk writes off the UI thread. Approval
still happens in the app.

The receiver can also recover a missing final HTTP zero chunk at EOF.
This requires a completed member, a zero-length cpio trailer, no data
after it, a clean DVZip block boundary and one `TotalBytes` header that
matches the encoded body exactly. A partial chunk header, a truncated
archive or a mismatched size still fails. This addresses two possible
failure modes. The earlier field log cannot identify which occurred.

On 2.4 GHz, sustained transfers start at 24 Mb/s for large unicast
frames. Two consecutive windows of 64 addressed frames with at most
10% retries allow a step to 54 Mb/s if the radio supports it. The
controller backs off on transmit errors, high retries, a master change
or 250 ms without addressed traffic. Discovery, short packets and the
5 GHz rate policy are unchanged. These are radio rates. Measure actual
file speed with the [timing log](archer.md#measuring-transfer-speed).

The automated run passed 365 protocol tests, 16 Windows app tests and
251 Rust tests. One hardware readback test was skipped. Ten successive
simulated round trips, the 10, 50 and 100 MiB series and the separate
100 MiB, 500 MiB and 1 GiB series matched SHA-256 in both directions.
The interruption checks covered a dropped connection
after 1 MiB and a complete upload with no final response. Both were
reported as failures and discovery worked again in the same session.

#### Live comparison on 18 December 2026

We sent the same 10,485,906-byte ZIP to one iPhone five times in
three successive Windows sessions. Each upload received a success
response. The tester confirmed all five arrivals.

| Radio helper and 2.4 GHz queue settings | First send | Second send |
|---|---:|---:|
| Preview 12, adaptive rate, 12 segments and 6 frames | 25.95 s | 28.29 s |
| Preview 11 helper, 24 Mb/s, 12 segments and 6 frames | 33.81 s | 81.03 s |
| Trial with adaptive rate, 14 segments and 8 frames | 74.17 s | — |

The larger queue helped the clean 4 MiB simulation (2.596 s versus
2.925 s) but took 67.649 s versus 66.141 s in the 50 MiB scattered-loss
simulation. We kept the smaller queue. The 10 MiB return with the larger
queue took 11.08 s and matched the original SHA-256.

Use these timings as individual observations. The sessions ran in order,
background software tests overlapped some sends, and the timing log
doesn't record the negotiated channel or the actual radio rate. The
earlier Preview 9 Fast session had faster 10 MiB sends than any of
these. More runs under controlled conditions are needed to establish
a typical speed change.

The next **100 MiB send failed** after 94.66 s. Windows had written
7,797,832 of 104,897,896 encoded bytes locally. The USB helper stayed
up and the longest local write gap was 2.01 s. The iPhone had switched
to Contacts Only. Neither observation tells us why the stream closed.
The return leg could not run. A separate trial with a smaller 8-segment
queue and 4-frame bursts delivered 10 MiB in 64.68 s on channel 6,
including a 9.76 s local write gap. We discarded that queue setting.

#### Recovery after a radio outage

After those live tests we capped the smoltcp data retransmission timer
at 512 ms on established outbound bridge sockets. This leaves two
256 ms radio schedules for an acknowledgment. It changes no Windows
TCP settings. The local 0BSD dependency patch is in `windfall-tcp.patch`
after applying the radio patch. The packaged source includes that change.

A virtual test dropped every transmission of a single 1,200-byte segment
until the specified time, then checked the data after delivery. With
a 3 s outage, the delay after recovery fell from 572 to 73 ms (5 to
7 transmissions). With a 10 s outage it fell from 600 to 241 ms (10 to
21 transmissions). More retries cost airtime. The 4 MiB clean 2.4 GHz
simulation took 2.974 s versus 2.925 s previously. The 50 MiB scattered
loss simulation still took 66.141 s. Run the Rust test filter
`bridge_recovers_when_a_burst` to reproduce the outages.

The final timer change has **no live iPhone result yet**. Repeat the
100 MiB send and return with a fresh visibility window and compare
SHA-256 before relying on it for large files.

### Preview 11 large transfers and recovery

On 16 December 2026 an Archer T2U and an iPhone completed a live
Windows-to-iPhone upload of a 104,857,740-byte ZIP. Windfall received the
success response after 222.48 seconds (0.47 MB/s). On the first return
the iPhone reported Sent, but Windows reported a closed connection before
a chunk header. No ZIP was saved. That error alone cannot tell how much
of the archive reached the PC.

On a second return in the same Windows session, the ZIP matched the
original SHA-256. The PC recorded 104,857,916 bytes including 176 bytes
of companion data in 85.78 seconds (1.22 MB/s), excluding 2.01 seconds
waiting for approval. These are single observations on one setup.
The 500 MiB and 1 GiB results below are software tests.

The USB sender prepares up to four independent 128 KiB DVZip blocks at
once and writes them in order. In an initial local comparison, preparing
a 100 MiB random file and a 200,001-byte companion took 1.99 seconds
with serial compression and 0.65 seconds with batching. The measurement
excludes wireless transfer. The radio helper and settings are unchanged
from Preview 9 Fast.

The simulated .NET and Rust peers exchanged 100 MiB, 500 MiB and 1 GiB
files plus the companion in one session. Both hashes matched on each
return. When the receiver disconnected after 1 MiB, the sender detected
a closed Windows pipe. In another test the receiver read the whole
request but closed before replying. Neither counted as success.
Discovery restarted after each interruption. A decline and a fresh
approved transfer worked on the same virtual radios. Windfall never
replays an accepted offer. The cause of Preview 8's physical disconnect
is still unknown.

During live testing the first Archer calibration failed because the
samples disagreed. Reopening the app worked. The packaged build retries
that specific startup failure once. The [optional timing log](archer.md#measuring-transfer-speed)
records the longest local write gap, whether the request was flushed and
how far interrupted receives got. These changes were tested separately
from the live transfers. Preview 11 passed 354 protocol tests and
16 Windows app tests.

### Preview 9 transfer measurements

On 15 December 2026 the same iPhone received both ZIPs in one Windows
session with the Archer T2U. The tester then repeated the sends in a
separate session with the faster settings. The tester confirmed all five
arrivals. Each time starts after approval and ends at the upload response.

| Windows to iPhone | Preview 8 | Preview 9 initial | Preview 9 Fast settings | Fast file speed |
|---|---:|---:|---:|---:|
| ZIP, 10 MiB | 29.76 s | 31.64 s | 18.45 s and 17.38 s | 0.57 and 0.60 MB/s |
| ZIP, 50 MiB | Failed partway | 248.66 s | 83.63 s | 0.63 MB/s |

The faster settings delivered 2.97 times the initial Preview 9 throughput
on the 50 MiB file. These are observations on one setup. The original
failure has not recurred in these two sends, and its precise cause is unknown.

In the initial Preview 9 session, the iPhone returned the 50 MiB ZIP in
44.36 s at 1.18 MB/s. Windows
recorded 52,429,122 bytes across the 52,428,946-byte ZIP and a 176-byte
`._` companion file. The ZIP's SHA-256 matched the Windows original.
The receive time excludes 0.91 s of consent wait.

The speed experiment used channel 6. The packaged helper applies the
tested settings on 2.4 GHz and omits the experiment's local radio counters.
It requests 24 Mb/s instead of 12 Mb/s for unicast data frames larger
than 1,000 bytes during sustained transfers. The hardware can fall back
to lower rates. Short frames, discovery and 5 GHz retain their previous
rates. The radio rate and the file speeds in the table measure different
things. The packaged build was retested with simulated peers.

### Preview 9 software tests

The original Preview 9 Windows bridge allowed 18 TCP segments of
unacknowledged data, with up to 12 queued frames per burst. Preview 9 Fast
keeps those settings on 5 GHz. On 2.4 GHz the limits are 12 segments and
6 frames. Socket capacity is set when connecting. A channel change can
update the burst limit without discarding pending data.
This gives smoltcp 0.12 less data to finish sending before it can retransmit
a missing segment. The receive buffer stays unchanged. Windfall combines
each prepared HTTP chunk and its framing into one write to the TLS stream.
The app stops a stalled upload after 90 seconds without local progress.
The timeout restarts as chunks finish. A successful response is still required.

All three queue settings used the same virtual link with a 160 ms transmit window
every 256 ms and 4 ms of added ACK delay. The 4 MiB cases allowed two
frames per open millisecond. The 50 MiB case allowed one. These figures
measure simulated time to receive the payload, excluding TLS and file handling.

| Virtual link | Preview 8 queues | 18 segments, 12 frames | 12 segments, 6 frames |
|---|---:|---:|---:|
| 4 MiB, no drops | 2.372 s | 2.418 s | 2.925 s |
| 4 MiB, every 113th frame dropped | 4.864 s | 2.847 s | 3.162 s |
| 4 MiB, every 43rd frame dropped | 49.796 s | 3.955 s | 3.477 s |
| 50 MiB, about 1% scattered loss, fixed seed | 88.666 s | 69.500 s | 66.141 s |

The smaller queues improved recovery in these loss tests and reduced
throughput on the clean virtual link. The simulator does not model radio
bit rates, distance or interference. A separate
test closed a real Windows named pipe through a simulated receiver after
1 MiB. The sender reported failure, then handled a decline and a successful
transfer without restarting. These tests cannot establish what closed the
connection on the physical iPhone in Preview 8.

### Preview 8 transfer measurements

In one Windows-to-iPhone session with the dedicated Archer, the tester opened the JPEG, played the MP4 and received the smaller ZIP. The timer starts after approval and ends at the upload response. These are individual observations.

| Test file | Time | File speed | Outcome |
|---|---:|---:|---|
| JPEG, 1.39 MB | 5.29 s | 0.26 MB/s | Opened on the phone |
| MP4, 0.59 MB | 0.48 s | 1.25 MB/s | Played on the phone |
| ZIP, 10 MiB | 29.76 s | 0.35 MB/s | Received |
| ZIP, 50 MiB | — | — | Failed partway with `Pipe is broken` |

The MP4 compressed to about half its original size. The 10 MiB ZIP was nearly incompressible. Its speed is a better estimate for a sustained transfer. The 50 MiB file passed in simulation. The cause of the live failure remains open. See [how to measure speed](archer.md#measuring-transfer-speed).

## Where it stands with an iPhone

An iPhone has sent files to Windfall's receiver running on Linux, with
[OWL](https://github.com/seemoo-lab/owl) providing `awdl0`. Photos arrived byte-for-byte
intact on iOS 26.6, 27.0 and 27.0.1: one image, several images in one share, and PNGs
whose upload mixed compressed and stored DVZip blocks. The log of every session is in
[protocol-notes.md](protocol-notes.md).

| | |
|---|---|
| iPhone → Windfall on Linux | **works**, verified on real devices. A share arrives whole or not at all; a failed one leaves nothing behind |
| Reliability | **about one transfer in three** recently: 3 of 10 in session 10, none of 17 at another place in sessions 11–12, then 3 of 10 there in session 13. Every recent success finished within about 15 s, and whether small files fare better is the open question |
| AirDrop from Windfall → iPhone | The tester received ten small text files on an iPhone from Windows using Preview 7 and an Archer T2U on 15 December 2026. Linux sending remains unverified. |
| Speed | **12–27 KB/s** in recent sessions on the one card tested (Intel AX211), 15–40 KB/s earlier. A 200 KB photo takes ~15 s, a 2.5 MB one ~100 s. Largest to arrive: 3.6 MB as one file, 6.4 MB as a four-photo share (267 s). ~25 MB fails |
| Phone setting | **Everyone for 10 Minutes** only. Contacts Only requires an Apple-issued identity, which a non-Apple device cannot hold |
| Windows AirDrop | The [Windows preview](https://github.com/UvejsGj/Windfall/tree/codex/archer-t2u) received a photo from an iPhone on 14 December 2026 and sent a text file to it on 15 December. Both tests used a dedicated Archer T2U (`2357:011F`) with WinUSB. No iPhone app or Linux bridge was needed. See the [repeat tests](https://github.com/UvejsGj/Windfall/blob/codex/archer-t2u/docs/archer.md) for results on that adapter. Other adapters remain untested. |

**Linux performance on the tested Intel card.** The AX211 can only
run plain monitor mode, not *active* monitor mode, so it never acknowledges the frames the
phone sends it. The phone takes every frame as lost and sends it again until its retry
limit. Six captures in session 10 all showed the same thing: 86% of the phone's frames to
us were resends, and each frame went out about seven times. Nine sessions of software and
configuration changes could not move the rate, because none of them could make this card
acknowledge. The record of what was tried and why each failed is in the notes.

The fix is an adapter whose Linux driver supports active monitor mode, typically MediaTek
on the `mt76` driver. [bridge-hardware-setup.md](bridge-hardware-setup.md) has the
criterion and a one-line test for any card.

## Status

| Milestone | State |
|---|---|
| 0. Capture Apple's Continuity BLE beacon | **done** — captured on iOS 26.6, contact-hash field confirmed |
| 1. Repo scaffold + transport seam | **done** |
| 2. Binary plist (`bplist00`) encode/decode | **done** — differentially checked against Python `plistlib` |
| 3. Self-signed TLS + minimal HTTP/1.1 | **done** |
| 4. Discover → Ask → Upload state machine | **done** — verified against opendrop, an independent implementation |
| 5. DVZip compression + CPIO `newc` archive | **done** — CPIO checked against bsdtar/libarchive |
| 6. Reaching an iPhone | **working, slowly and intermittently** — real iPhones on iOS 26.6, 27.0 and 27.0.1 have AirDropped files to Windfall, arriving intact. Over Linux + OWL, at 12–27 KB/s and roughly one transfer in three in recent sessions, on the hardware tested. See [where it stands](#where-it-stands-with-an-iphone) |

Test the current checkout with `dotnet test`. The automated suite does not measure radio performance.

## Branches

| Branch | Use it for | What has been tested |
|---|---|---|
| [`main`](https://github.com/UvejsGj/Windfall/tree/main) | Core protocol, Windows app and CLI | Ordinary Windows Wi-Fi supports LAN peers. Native iPhone discovery needs an AWDL radio. |
| [`linux`](https://github.com/UvejsGj/Windfall/tree/linux) | AirDrop with Linux and OWL | Real iPhone → Linux transfers succeeded intermittently. The reverse direction is unverified. |
| [`phone-page`](https://github.com/UvejsGj/Windfall/tree/phone-page) | QR code and Safari over a trusted local network | A real iPhone sent and received files through the browser. |
| `codex/archer-t2u` (this branch) | Windows AWDL preview with an Archer T2U or an existing `awdl0` | The tester confirmed ten Windows sends in one Preview 7 session. All ten returns matched their source files. |

## Layout

```
src/Windfall.Protocol/
  Plist/          bplist00 reader and writer
  Http/           minimal HTTP/1.1 client and server over one owned connection
  Tls/            self-signed certificates and the no-validation TLS setup
  Archive/        CPIO newc reader and writer
  Compression/    DVZip chunked zlib, gzip fallback
  Dns/            DNS wire format for mDNS
  Discovery/      ITransport seam, mDNS, the infra-Wi-Fi and bridge transports
  AirDrop*.cs     the Discover/Ask/Upload state machine, both halves
  PeerText.cs     peer text made safe to show, and the rules for safe saved names
  PreviewImage.cs which preview bytes may reach an image decoder
src/Windfall.App/                   WPF desktop app, AirDrop-styled
tests/Windfall.App.Tests/           Windows Bluetooth discovery tests using a simulated adapter
src/Windfall.Cli/                   send / receive / browse
src/Windfall.Tools.ContinuitySniffer/  milestone 0 BLE capture
src/Windfall.Tools.ContactHash/        local contact-hash probe
tools/windfall-bridge.py            the Linux-side AWDL relay daemon
tools/owl-session.sh                brings OWL up for a field session on Kali, and logs it
tools/retry-capture.sh              counts the phone's resent frames during a transfer
tools/plist_oracle.py               plistlib fixtures and differential oracle
docs/                               ADRs and reverse-engineering notes
site/                               the project website: one page and its link-preview image
assets/                             the mark the icon is drawn from, and the README banner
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

See [CONTRIBUTING.md](../CONTRIBUTING.md). Results from real Apple devices are especially
welcome, working or not; there is an issue template for them. Report security problems
privately, as [SECURITY.md](../SECURITY.md) describes, not in a public issue.
