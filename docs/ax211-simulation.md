# AX211 software simulation

[Built-in Wi-Fi status](../drivers/ax211/README.md) · [Driver research](ax211.md)

This test sends generated files between two programs on one Windows PC.
It uses the real Windfall protocol and AWDL code with two radios in memory.
It cannot determine whether an AX211 can transmit AWDL frames or keep an
internet connection active during AirDrop.

The [complete offline suite](ax211.md#run-the-complete-offline-suite)
also checks both driver builds and writes a JSON report. For just the
simulator, use the steps below.

## Reproduce the test

Use Windows x64, PowerShell 7.2 or later, Git, .NET 8, the Windows SDK,
MSVC C17 build tools and Rust with the MSVC toolchain. Start in the Windfall repository root
on `codex/ax211-native`. No WDK, Intel files, admin access or radio is needed.

1. Prepare a sibling `..\Windfall-radio` using the [radio source steps](technical-guide.md#run-the-simulation-first).
   Start at `$patch =` and stop after the `TCP patch failed` check.
   This pins WinDrop at `45a25904e599caec3cc8c39058e9fcad154f018f` and
   applies both Preview 12 patches. Skip the Archer build and setup.
2. If dependencies are missing, populate the caches once with
   `cargo fetch --locked --manifest-path ..\Windfall-radio\Cargo.toml --target x86_64-pc-windows-msvc`
   and `dotnet restore tests/Windfall.UsbCheck`. Source preparation and
   uncached dependencies need network access.
3. With dependencies cached, run the following offline. Choose a fresh
   sibling directory for `-Stage` each time. If `CARGO_TARGET_DIR` is set,
   the build prints the actual executable path to use in `$sim`.

```powershell
./drivers/ax211/build-sim.ps1 -RadioSource ../Windfall-radio -Stage ../Windfall-sim
$sim = (Resolve-Path ../Windfall-sim/target/release/windfall-sim.exe).Path
dotnet build tests/Windfall.UsbCheck -c Release --no-restore
if ($LASTEXITCODE) { throw 'Test harness build failed' }
$test = 'tests/Windfall.UsbCheck/bin/Release/net8.0/Windfall.UsbCheck.dll'
dotnet $test --ax211 $sim --rounds 10
if ($LASTEXITCODE) { throw 'Repeated transfers failed' }
dotnet $test --ax211 $sim --revoke
if ($LASTEXITCODE) { throw 'Channel withdrawal failed' }
dotnet $test --ax211 $sim --lose-reply
if ($LASTEXITCODE) { throw 'Lost reply recovery failed' }
dotnet $test --ax211 $sim --lose-confirmation
if ($LASTEXITCODE) { throw 'Post-save confirmation test failed' }
dotnet $test --ax211 $sim --recovery
if ($LASTEXITCODE) { throw 'Replacement helper tests failed' }
dotnet $test --ax211 $sim --large
if ($LASTEXITCODE) { throw 'Large transfers failed' }
```

For a longer run with at least 6 GiB of free temporary space, use
`dotnet $test --ax211 $sim --stress`. The test creates random data in
temporary directories. The simulated peer accepts only inside the isolated
test harness. The Windows app's normal consent behavior is unchanged.

Two optional commands target [queue changes](ax211.md#safe-send-queue-renewal).
Use the same temporary space allowance for these.

* `dotnet $test --ax211 $sim --reject-renewal` makes the scheduler return
  an old queue ID during a 160 MiB upload and checks recovery with fresh consent.
* `dotnet $test --ax211 $sim --sustained` runs five separate 1 GiB file
  pairs through one pair of simulated radios. Each round generates new
  data and verifies both files by name and SHA-256. The current pair
  is removed before the next round starts.

### Mixed file selections

After building the simulator and test harness above, run the following
with at least 1 GiB free in the temporary directory.

```powershell
dotnet $test --ax211 $sim --file-cases
if ($LASTEXITCODE) { throw 'File selection checks failed' }
```

The test generates all 19 files in temporary storage. It sends three
selections from .NET to Rust and back using the same simulated radios.

| Files | Bytes per direction | Coverage |
| ---: | ---: | --- |
| 1 | 0 | An empty file on its own |
| 10 | 13,192 | Spaces, accents, Chinese characters, emoji, sizes around 4 KiB and an empty companion |
| 8 | 169,803,776 | Sizes around 64 KiB and 256 KiB, a 160 MiB random file and 1 MiB of zeros |

The receiver checks the exact set of names in each return offer. For
example, Rust returns the decomposed accent in `Cafe\u0301.bin` as
`Café.bin` in Unicode NFC. The test also checks the length and SHA-256
of each returned file and the byte total for the selection.

Add `-FileCases` to the [offline suite](ax211.md#run-the-complete-offline-suite)
to check the transfer summaries and queue renewals. Include `-MappedTransfers`
and the pinned fixtures to exercise the Windows callbacks in memory too.
The suite also tests the log reader with a complete example and nine
invalid examples. These results cover software behavior only.

### Reaching the Windows send limit

The portable simulator can distinguish old replies using a generation
number. The Windows callback endpoint retires each of its 31 send
queue IDs for the entire packet session. Each ID allows 65,536
submissions. The next send after 2,031,616 confirmed submissions must
stop without issuing a packet, reusing an ID or starting a new queue.

Add `-MappedLimit` and `-MappedTransfers` to the
[complete offline suite](ax211.md#run-the-complete-offline-suite)
with both pinned fixtures. This opt-in test sends a 65,537-byte file
and a 384 MiB random file repeatedly over one link. It checks both
files after each completed offer, removes the copies and changes
the first file for the next offer. It never advances a counter or
injects a failed allocation to reach the limit.

When the endpoint stops during an upload, the test requires an empty
inbox and no automatic rediscovery or replay. It starts a separate
session, declines the first offer and checks for an empty inbox again.
After fresh consent it checks both original files by name, size and
SHA-256. The log readers check the 30 queue changes, 61 scheduler
commands, final ticket, interrupt acknowledgements, cleanup and fresh
queue sequence. These counts describe a simulated session. They do
not predict a physical card's file size limit.

### Interrupted uploads

The first two [interruption checks](../tests/Windfall.UsbCheck/InterruptedUpload.cs)
pause an accepted two-file upload after the sender writes 1 MiB.
They verify the first staged member and wait for the second to open.
Only the loopback simulator accepts the fault commands. In these two cases
the sender must report failure, the receiver must finish cleanup and
the inbox must be empty.

* `--revoke` withdraws channel permission. The simulator acknowledges
  the stop and clears both directions. Windfall must leave that link
  closed. The test starts a separate session for the next offer.
* `--lose-reply` lets a TCP data frame reach the other radio's receive queue
  and withholds its transmit completion. It advances the virtual clock
  by five seconds to exercise the shared watchdog. The
  [simulation owner](../src/Windfall.Protocol/Discovery/Ax211Simulation.cs)
  requires an explicit expiry event. A pipe error alone cannot restart it.
  It closes the old helper, launches a fresh pair and rediscovers the
  peer once. The interrupted transfer is never reported as successful.

Recovery restores discovery. It never replays the files or carries
consent into a new session. The test declines a fresh offer on the
recovered link before accepting another. Both original filenames and
SHA-256 digests must match after the accepted transfer. All ten repeated
lost reply tests passed on Windows x64. This exercise does not start a
physical adapter or enable retries in the Windows app.

The third check, `--lose-confirmation`, waits until both files are in
the receiver's inbox. It withholds the transmit completion for the
final HTTP response. The simulator skips packets without TCP payload,
including empty acknowledgements. The receiver must report both saved
files and the sender must report an unconfirmed upload. Discovery
restarts once. A declined new offer must leave exactly one copy of each
original, with both hashes unchanged. Ten consecutive runs passed.

### When discovery cannot restart

The [recovery checks](../tests/Windfall.UsbCheck/RecoveryCheck.cs) run
seven more interrupted uploads. Each loses a reply after the receiver
has started saving the second file. Only the replacement helper is a
test stand-in. Keep the built `Windfall.UsbCheck.exe` beside its DLL.

| Interruption | Required result |
| --- | --- |
| Missing helper or exit during discovery | The offer fails once and no peer remains selected. |
| Cancellation before readiness or during discovery | The replacement exits and the session can accept a new offer. |
| Two simultaneous close requests | Both finish and the closed session rejects future offers. |
| Cancellation while connecting to the new peer | The pending request finishes with cancellation and releases the helper. |
| No peer appears for 20 seconds | Discovery reports a timeout and releases the helper. |

Each test checks the empty inbox and counts helper starts and offers.
While the replacement is starting, another offer must be rejected.
Except after close, a new call starts a real simulator and the recipient
declines. No test resends an interrupted upload automatically.

## What runs

- The [build script](../drivers/ax211/build-sim.ps1) checks for both
  prerequisite patches, copies the prepared sources and applies a
  [simulation overlay](../drivers/ax211/sim/bridge.patch) to a separate
  entry point. It verifies the original and generated helper source hashes.
  The shared Rust workspace still builds library dependencies for other
  radios. The simulator only accepts `--simulate` and `--interop`. Both
  paths create the virtual pair. They disable Bluetooth and use local
  named pipes to carry data between the .NET and Rust processes.
- The [startup model](../drivers/ax211/sim/firmware.rs) uses controller
  type `037`, radio type `10D`, API 89 and a fictitious three-word SKU.
  Each boot waits for simulated firmware, profile, calibration and queue acknowledgements
  within ten virtual ticks. Stale completions cannot start a new generation.
  The simulator and the [offline checker](ax211.md#compare-a-saved-calibration-reply)
  decode the same 12-byte calibration notification. Both radios issue
  [separate requests](ax211.md#calibration-reply-ownership-in-the-simulator)
  before either receives a reply. The simulator processes replies in
  reverse order and checks both for zero status before setting up queues.
  Failed boots require a reset. The events and timings are test inputs.
  No Intel code executes and no real calibration profile is selected.
- Both endpoints supply the same synthetic [channel 6 reports](ax211.md#offline-station-and-channel-checks)
  before opening a queue. The [host shim](../drivers/ax211/sim/packet-host.c)
  checks the two reply bodies with the offline decoder and requires
  an exact match to the 512-byte fixture. A failure at either end clears
  both sessions, including any receive pages posted by the first endpoint.
  A changed report during operation withdraws the channel. An old report
  cannot close a new session or restore one that was withdrawn. These
  inputs cannot establish permission to use any physical channel.
- The [radio backend](../drivers/ax211/sim/mod.rs) implements the existing
  `RadioPhy` interface. Each end has 128 transmit slots and 128 receive
  slots for frames of up to 2,346 bytes. A full transmit queue returns
  `Busy` before accepting the frame. Processing a receive frees capacity.
  Stopping either end clears both directions. The model uses owned buffers
  and a shared lock. It performs no DMA or kernel calls to a radio driver.
- Each endpoint opens a [driver packet session](ax211.md#packet-sessions)
  after its simulated firmware starts. The simulator calls the same C
  functions as the static Windows driver library for send, completion,
  receive and shutdown. It uses memory-only callbacks in place of Windows
  device events. A restart requires new sessions on both ends.
  The [mapped packet path](ax211.md#mapped-packet-queues) translates
  software offsets into a fixed set of invented device addresses.
  Rust checks those addresses independently, including the gaps between
  frame buffers. The simulated receiver fills the descriptor-selected
  page and advances a 4,096-entry completion ring before C decodes it.
  The [queue setup](ax211.md#channel-and-queue-configuration-in-memory)
  check assigns queue 7 and starts at position 65,520. The 16th accepted
  command crosses the 16-bit boundary. A simulated firmware response
  must release the sender's slot before a frame reaches the peer.
  Rust echoes the short command header and checks the full ticket
  [resolved by the driver](ax211.md#matching-firmware-replies).
- Received frames enter the [notification stream](ax211.md#notification-stream)
  on delivery. Setup and send replies join the same queue. When a send
  completes behind incoming frames, the simulator decodes those frames
  first and holds them for the application's next reads. The application
  still sees at most 128 pending frames per endpoint. Stopping a session
  clears both unread notifications and frames awaiting application delivery.
- Both transfer modes use channel 6 at 20 MHz. Before sending, the
  [transmit planner](ax211.md#offline-transmit-commands) prepares one
  command per frame. Rust checks and rebuilds the frame from its three
  spans. Full queues and invalid frames consume no command index. A delayed
  completion with a reused index cannot release another pending frame.
  The simulator can model local failure or cancellation. Delivery to the
  virtual receive queue does not prove a peer accepted a file.
- Every received frame goes
  through the [C decoder](../drivers/ax211/packet.h) before delivery to
  the AWDL engine. The [Rust adapter](../drivers/ax211/sim/decoder.rs)
  creates a synthetic Intel descriptor, QoS padding and dummy FCS bytes.
  It compares the decoded bytes, channel, timestamp and signal level with
  the original. Rejected frames never fall back to the original payload.
  The [build overlay](../drivers/ax211/sim/decoder.patch) uses the existing
  locked C compiler dependency in the staging folder. No driver is linked.
- In separate radio unit tests, each side can independently
  tune to 2.4 or 5 GHz using the shared channel plan. Both ends must be on
  the same primary channel when a frame is submitted. A 40 MHz MCS frame
  requires 40 MHz at both ends. Invalid retunes preserve the previous tuning.
  The `missed` counter records frames lost to different channels or receive
  widths. Tests cycle through channels 44, 149 and 6 in both directions.
  These virtual settings do not authorize or initiate any real transmission.
  The model omits real radio timing, propagation, interference, hardware
  acknowledgements and interrupt behavior. Elapsed times are local test
  measurements only.

## Verification

The Rust suite exercises startup failures, queue saturation and retry,
bidirectional traffic, wraparound, stale packets after restart, the shared
radio conformance checks and bridge shutdown. The .NET harness requires
`Simulated-AX211` during discovery when `--ax211` is set.

The transfer tests cover discovery, TLS, Discover, Ask, Upload, archive
handling and a separate return connection from an independent Rust peer.
Each round checks the file count, names, total bytes and both SHA-256
digests. The larger suites also force a disconnect after 1 MiB and a
missing final response. Both must report failure and allow rediscovery.

### Transmit and receive verification on Windows x64

All 53 Rust tests passed, including malformed sender and payload checks,
queue saturation, retry, command index wraparound, sleep and stale
completions. One test submits 65,537 commands in one session and replays
an old response when the slot, short command index and 16-bit scheduler
position repeat. The [virtual scheduler](../drivers/ax211/sim/scheduler.rs)
checks both the outgoing command and the number of results already read
before it retires a queue. A second test issues 2,031,617 commands and
replays the first reply when even the queue number repeats. Its original
generation cannot release the new send. The [Windows interrupt path](ax211.md#safe-send-queue-renewal)
has no such generation on the wire and refuses to reuse the number.

The control index wraps separately from the send sequence. A follow-up
[regression test](../drivers/ax211/sim/tests.rs) starts and stops the
same simulated device 257 times, preserving the host ticket. The index
wraps to zero on ADD in session 254, REMOVE in session 255 and initial
setup in session 256. Both replacements start from unaligned host tickets.
Replaying the first session's identity cannot confirm a later send.

The [upload fault test](../tests/Windfall.UsbCheck/InterruptedUpload.cs)
arms a queue rejection after the receiver stages a partial file. The
virtual scheduler stops the old queue, then proposes its old ID for the
replacement. The driver refuses it. The receiver removes the partial
copy and Windfall retires the session without rediscovery or replay.
A new session must respect a decline before a fresh offer can deliver
the two original files. Both returned names and SHA-256 hashes matched.
The [control event tests](../tests/Windfall.Protocol.Tests/Ax211SimulationControlTests.cs)
check that missing, duplicate and out-of-order events cannot turn a queue
rejection into automatic rediscovery. A closed pipe after the request
retires that session even when the helper never confirmed the rejection.
Only a confirmed rejection counts as a successful fault test.

Other tests cover two-way traffic with a full receive
window, unrelated records and sleep with frames awaiting delivery.
Startup tests change 14 byte positions independently on each endpoint.
They also release a delayed reply from a separate thread after restart
32 times. Each time, only the new request can complete startup. A malformed
reply on either side cancels startup for both radios.
The simulator also tests one through seven preexisting entries, a full
eight-entry queue, a missing owner and a stop with a reply still queued.
The refresh test checks queued traffic before and after withdrawal.
The simulator also packs incoming records into [shared pages](ax211.md#packed-pages-and-deferred-delivery).
A 40-frame test reads across the 16-result boundary and interrupts the
second burst. No prefetched or unread frames survive a restart.
Every record goes through [simulated completion interrupts](ax211.md#replaying-completion-interrupts)
before it can reach the protocol engine.
The simulator uses the same [deferred publication policy](ax211.md#deferred-publication-on-windows)
as the driver library, with synchronous calls under the link lock.
The simulator [refills receive buffers](ax211.md#refilling-the-receive-window)
in groups of 16. The restart test checks partially consumed groups.
The [Windows interrupt harness](ax211.md#send-confirmations-and-incoming-packets)
separately tests automatic receive credits in groups of eight. The file
transfer simulator supplies the original session and generation for each
send. It shares the driver's matching and retirement code. A send response
triggers publication of the waiting records before the simulator confirms
the result. One test holds 40 incoming frames ahead of two confirmations
and delays reading them for six seconds. Another verifies that reading a
saved result and replaying a duplicate cannot extend the next send's wait.
The C host suite with both fixtures passed 431,599 checks in the regular
and AddressSanitizer builds. It tests all 256 command indices and the
maximum frame length. The static library includes both packet codecs.
The two SYS files exclude them. Handoff, health checks and deferred
dispatch share a clock for each direction. The simulator starts waiting
at handoff even without a health poll. A new send cannot hide the
expiry of an earlier one. Tests deliver a reply at 4,999, 5,000
and 5,001 ms without an intervening poll. Only the first succeeds.
A full receive queue pauses the clock for sends to that receiver.
Tests hold it full for 60 simulated seconds, resume the queued transfer
and separately verify that a lost reply in the reverse direction still
expires. A restart rejects the old completion before accepting a fresh one.

### Mixed send and receive verification

The [mixed confirmation build](https://github.com/UvejsGj/Windfall/commit/137c7719b8afc82a95444f3b26a836d6071bccca)
passed all 24 stages with both firmware fixtures, 50 rounds and stress
testing enabled. All 50 pairs came back with matching SHA-256 hashes.
Their timers totaled 26.091 seconds. The longest round took 0.633 seconds.
All seven recovery cases passed. Both driver images and the INF matched
the preceding receive-only build byte for byte.

Each larger transfer also returned both files with matching SHA-256
hashes. The times include the 200,001-byte companion file, test data
generation and local processing in both directions. Both radios ran in
memory on the same Windows PC. No AX211 or iPhone carried the traffic.

| Random file | Standard round trip | Stress round trip |
| --- | ---: | ---: |
| 10 MiB | 1.407 s | — |
| 50 MiB | 6.942 s | — |
| 100 MiB | 14.140 s | 12.891 s |
| 500 MiB | — | 66.267 s |
| 1 GiB | — | 144.370 s |

### Earlier calibration build

The [build with the calibration reply queue](https://github.com/UvejsGj/Windfall/commit/608a81b2fae90be7020441342da15adbe5420762)
passed all 24 stages of the offline suite with both fixtures, 50 repeats
and stress testing enabled. That includes 64 checker cases, 391 protocol
tests, 16 desktop tests, three interrupted uploads and seven recovery
cases. Each round below included a 200,001-byte companion file. Both
hashes matched after each return. The timer includes data generation
and local processing. A second offline test ran on the PC during part
of this run. These times do not measure AX211 throughput.

| Random file | Simulated round trip |
| --- | ---: |
| 100 MiB | 15.08 s |
| 500 MiB | 73.46 s |
| 1 GiB | 135.99 s |

### Receive decoder verification on Windows x64

The same Windows harness ran 50 rounds per configuration with two files
per round (3,145,747 and 200,001 bytes), refreshing discovery each time
without restarting the radios. Both file hashes matched in every round.
The total sums the harness's per-round timers, including rediscovery.

| Simulator configuration | Total for 50 rounds | Slowest round | Rounds above 5 seconds |
| --- | ---: | ---: | ---: |
| Earlier single-band build without the C decoder | 29.60 s | 0.72 s | 0 |
| C decoder on channel 6 with dual-band discovery | 188.51 s | 40.50 s | 6 |
| C decoder and discovery both on channel 6 | 28.92 s | 0.91 s | 0 |

The AWDL engine can switch to 149 and 44 when 5 GHz is advertised.
The C decoder filters those frames. The transfer simulator now advertises
only its supported tuning, while unit tests still cover dual-band retunes.
All 16 Rust tests passed. Reproduce the longer run with
`dotnet $test --ax211 $sim --rounds 50`. These timings measure local
software behavior. No data traveled over Wi-Fi.

The final configuration also passed a separate ten-round run and the
10, 50 and 100 MiB cases with a companion file in each. Every return
matched both hashes. The harness detected two forced disconnects,
removed the partial file, rediscovered the peer and respected a decline.

### Earlier dual-band simulator verification on Windows x64

All 13 Rust tests passed. The transfer harness completed ten consecutive
two-file round trips and six large-file rounds (10, 50, 100, 100, 500 and
1,024 MiB, each with a companion file). All 16 pairs matched both SHA-256
digests. Forced disconnects, rediscovery, partial-file cleanup and decline
checks passed. Channel changes were exercised separately by Rust tests.
The file transfers ran entirely on the PC.

### Original Windows x64 run

| Check | Result |
| --- | --- |
| Rust radio, startup and bridge tests | 11 passed on both builds |
| Existing .NET suites | 365 protocol and 16 desktop tests passed |
| Ten rounds without restarting the radios | 10/10 on the first build and 10/10 after a clean rebuild |
| Large files | 10, 50 and 100 MiB returned intact |
| Stress run | 100 MiB, 500 MiB and 1 GiB returned intact |
| Disconnect and consent checks | Partial copy removed, decline respected, both forced disconnects detected and peer rediscovered |
| Invalid simulator arguments | Unknown mode and extra argument rejected |

All 26 two-file round trips matched both original hashes. The largest
pair contained 1,073,741,824 and 200,001 bytes. These results cover the
software path only. Physical AX211 operation and iPhone compatibility
through this provider remain unverified.
