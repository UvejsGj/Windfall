# Windfall on built-in Wi-Fi

**The Intel AX211 cannot yet send or receive AirDrop files with Windfall on Windows.**
Keep your Intel driver installed. For real transfers, use the
[Archer T2U preview](https://github.com/UvejsGj/Windfall/tree/codex/archer-t2u)
or [Safari over home Wi-Fi](https://github.com/UvejsGj/Windfall/tree/phone-page).

## Driver progress

An [observation-only tool](../../docs/ax211.md#observe-the-ax211-without-a-scan)
checks Intel radio state, supported Wi-Fi types, the current mode and
Windows interface counters. It uses C++ Build Tools and the Windows SDK and
has no scan or configuration command. This checks the Windows interface
while Intel remains in control. AirDrop on the AX211 still needs hardware
validation.

We [ran one Wi-Fi scan on a real AX211](../../docs/ax211.md#one-windows-scan-with-intels-driver)
with Intel's driver in control. Windows reported completion in 1.14 seconds.
Ethernet stayed connected. This confirms that Windows can request a scan.
We still need to test AirDrop on this card.

We also [checked how Windows set up the card](../../docs/ax211.md#checking-a-real-ax211-with-intel-in-control).
Windows assigned the card three
interrupts, which let the card signal Windows when it needs attention.
We [tested that arrangement in software](../../docs/ax211.md#three-interrupt-software-test),
including what happens when an error arrives at the same time as a packet.
The [experimental driver code](../../docs/ax211.md#three-windows-interrupt-objects)
now sets up all three signals again after a reset. If a setting changes
or the card stops responding, Windfall stops startup. A simulated card
passed 64 power cycles with the settings erased each time. We still need
to verify the settings and signal delivery on a real AX211.

The first test of Windfall's own driver is a [chip identity check on a separate lab PC](../../docs/ax211.md#first-physical-test-with-secure-boot).
It needs a Microsoft-signed test package. Windfall hasn't run its own
driver on the card yet. Keep Secure Boot enabled.

Windfall now [checks saved firmware records](../../docs/ax211.md#firmware-evidence-for-queue-retirement)
for signs that the card discarded packets or still had work to do.
In tests, it also stopped a transfer when the simulated card reported
a [change to the local Wi-Fi rules](../../docs/ax211.md#changes-during-a-session).
We still need measurements from a real AX211 before Windfall can
safely use the card.

We [sent files up to 1 GiB through the Windows driver code](../../docs/ax211.md#file-transfers-through-windows-callbacks)
using a simulated card. Every file came back byte for byte. Windfall
switched send queues 18 times during the larger test. Both ends ran
on one PC. This test can't tell us how fast an AX211 will be with
an iPhone.

We also made the simulated card refuse a queue change during a
160 MiB upload. Windfall stopped, removed the unfinished copy and
waited for a new transfer. The next attempt required permission again.

The simulated card now [checks outgoing packets](../../docs/ax211.md#mapped-scheduler-commands)
directly in the driver's buffers. It keeps its own count of packets
it has finished reading. Before Windfall reuses the buffers, both
sides have to agree that every packet is accounted for.

In one Windows test, Windfall sent over two million packets while
keeping incoming packets in order. It [switched send queues](../../docs/ax211.md#safe-send-queue-renewal)
30 times. When it ran out of safe choices, it stopped sending and
kept receiving. After the simulated card restarted, sending worked
again. We still need to verify this on a physical card.

The Windows test driver now [handles send results alongside incoming packets](../../docs/ax211.md#send-confirmations-and-incoming-packets).
When the simulated card confirms a send, Windfall can stop waiting
even if the app is still reading earlier packets. We tested 65,536
sends and checked that an old reply couldn't mark a new packet as sent.
These confirmations cover individual packets. The receiving device
still has to accept and save the file.

The [receive tests](../../docs/ax211.md#receive-interrupts-and-automatic-refill)
also handled 8,200 frames in order. The driver paused when the app
fell behind and resumed as space opened up. All tests used a simulated card.

The [AirDrop simulator now uses the driver's packet buffers](../../docs/ax211.md#mapped-packet-queues).
It copies outgoing frames into those buffers and reads incoming frames
back from them. We tested what happens if a packet arrives twice, a
queue fills up, or a reply changes while waiting. All tests ran on the
PC without taking control of Wi-Fi.

Windfall now has code to [send startup commands to the AX211](../../docs/ax211.md#pcie-startup-transport)
and check its replies. We tested four calibration profiles and 37 ways
startup can go wrong on a simulated card. The real card still needs
testing, and sending or receiving files through it stays disabled.
There is no driver to install for this test.

We tested [Windows startup, sleep and removal](../../docs/ax211.md#windows-device-lifecycle)
in software. The [combined startup and packet tests](../../docs/ax211.md#integrated-driver-check)
covered 64 power cycles and 24 startup failures.

Windfall now recovers memory after an interrupted startup. If the
firmware stops responding, it can ask Windows to reset just the card.
If it can't confirm the card has stopped using memory, it keeps that
memory reserved and blocks another attempt in the same driver session.

We also ran the [identity probe code](../../docs/ax211.md#test-the-probe-without-a-driver)
in a regular Windows program. It read simulated card details and handled
startup failures without installing anything. No Windfall driver has
run on a physical AX211.
We made a [test-signed copy of the identity probe](../../docs/ax211.md#offline-lab-package).
It can only read the chip identity. Windows does not trust the test certificate.
There is nothing to install. Keep Secure Boot on.

The simulator now uses the driver's [send and receive code](../../docs/ax211.md#packet-sessions).
It waits for startup to finish before accepting files. When the simulated
card goes to sleep, Windfall clears queued packets and ignores late replies
from the previous session.

Windfall now handles incoming packets and replies from the simulated
card in the same order they arrive. If a send finishes while incoming
packets are waiting, Windfall keeps those packets for the app to read.
We tested sending and receiving at the same time with a full queue.
The simulator also processes packets in small batches. We checked that
pausing halfway through a batch keeps the remaining packets in order.
We also tested delayed and repeated signals from the simulated card.
Windfall waits for the right signal before releasing each batch.

The simulator now checks that packets belong to the selected device.
We stopped a two-file transfer while the second file was being saved.
Windfall removed both unfinished copies. A new transfer asked for
permission again and both files matched the originals.

We also checked what happens when the simulated card falls behind.
Windfall keeps outgoing packets in order and prepares space for up to
16 incoming packets at a time. A reply that arrives before the card
gets a packet cannot mark that packet as sent.

If a reply goes missing, the simulator searches for the other device
once. It never resends a file on its own. We tested cancelling the
search and closing Windfall while it was still looking. Both stopped
the search and left no unfinished files.

We also tested what happens if the simulated card stops responding
during startup. Windfall keeps the connection closed if it gets the
wrong reply or no reply at all. We still need to test startup on a
separate PC with a signed driver.

During startup, the simulator checks which card asked for each
[calibration reply](../../docs/ax211.md#calibration-reply-ownership-in-the-simulator).
A late reply from an earlier run cannot make either card appear ready.

## What works in the simulator

Two virtual radios on one PC completed 50 consecutive round trips
and separate tests with 10, 50 and 100 MiB files. Every file came back intact.
They also returned a 500 MiB file and completed five 1 GiB round trips
without restarting. Every file matched the original.
When the simulated card rejected a new queue during an upload, Windfall
removed the partial copy. It waited for a new offer and permission
before sending the files again.
These results don't predict real Wi-Fi speed.

The [startup tests](../../docs/ax211.md#startup-memory-and-events) also
covered 58 ways memory allocation could fail and 7,776 sequences of
events, including late replies and cancellation. All passed in software.
We still need to verify that the physical card can start, exchange data
with an iPhone and keep your normal Wi-Fi connection working.

## Check a PC without changing Wi-Fi

To build just the checker, use PowerShell 7.2 or later with Visual Studio
2022 C++ x64 tools and Windows SDK 10.0.26100.0. From the repository root
choose a fresh directory and run

```powershell
./drivers/ax211/build.ps1 -CheckerOnly -Output ../inventory
../inventory/WindfallAx211Check.exe --driver-info
```

This build needs no Windows Driver Kit. It produces an EXE and an object
file and stops before running either tests or device inventory. See the
[tool paths and offline checks](../../docs/ax211.md#building-only-the-inventory-checker)
for a separate Windows installation.

Run `WindfallAx211Check.exe` as a normal Windows user. It checks Windows
device information and reports whether the matching card is connected.
It doesn't scan nearby networks, display your network name, or change
your connection.

A match means the PC has the research target. It says nothing about radio
operation. A different AX211 can have a different device ID. Even if the
card is disconnected, leave the Intel driver installed.

## Keep a recovery copy

Keep a [recovery plan](../../docs/ax211.md#recovery-plan-for-a-future-lab-session)
and a verified copy of the Intel driver on a separate drive before any
future hardware trial. The backup does not include your personal files.

The backup tool recognizes the 10 files shipped with Intel 23.60.1.2 and
the previous 17-file package layout seen with 24.90.0.3. Keep
`recovery-layout.ps1` and `sdk-sign-tool.ps1` beside `save-recovery.ps1`.
If the files differ,
leave the installed driver in place and review the package before retrying.

After a Windows update, use the [backup tool](../../docs/ax211.md#local-driver-backup)
with `-VerifyOnly` to compare your saved ZIP with the installed Intel driver.
It checks the files without extracting them or changing your backup.
If the driver version changed, make a new backup and keep the old one.
Keep both local. They contain no Wi-Fi passwords.

Save the printed checksum separately from the ZIP. If the original driver
is no longer available, you can [check a backup copy](../../docs/ax211.md#verify-an-offline-recovery-copy)
without installing anything. An exact match tells you the copy is intact.
Restoring the driver has not been tested.

## What the offline check tells you

Developers can use `--inspect-pair` to verify two local files without
checking the PC. The files contain four possible radio profiles. The
checker cannot tell which one your PC needs. It never applies a profile
or loads firmware. You don't need these files for the normal PC check.
The [identity check](../../docs/ax211.md#compare-a-saved-identity-with-the-pinned-pair)
can compare saved lab records with those files. It cannot collect records
from your PC or prove that the card will work.
The [calibration check](../../docs/ax211.md#compare-a-saved-calibration-reply)
reads a saved reply. It cannot start calibration or confirm that the
reply came from this PC.
The [channel checker](../../docs/ax211.md#offline-station-and-channel-checks)
also works with saved test data. It cannot change your Wi-Fi settings.
See the [development notes](../../docs/ax211.md) for commands and results.
Developers can [run the complete software checks](../../docs/ax211.md#run-the-complete-offline-suite)
without connecting an iPhone or changing the PC's Wi-Fi driver.

**Keep the manufacturer's driver installed.** The research driver
has no Microsoft signature. Replacing Intel's driver would remove
normal Wi-Fi on that card. Leave Secure Boot
and driver signature enforcement enabled.
