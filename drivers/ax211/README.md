# Windfall on built-in Wi-Fi

**The Intel AX211 cannot yet send or receive AirDrop files with Windfall on Windows.**
Keep your Intel driver installed. For real transfers, use the
[Archer T2U preview](https://github.com/UvejsGj/Windfall/tree/codex/archer-t2u)
or [Safari over home Wi-Fi](https://github.com/UvejsGj/Windfall/tree/phone-page).

## Driver progress

We tested [Windows startup, sleep and removal](../../docs/ax211.md#windows-device-lifecycle)
in software. The simulated card completed 64 power cycles. We also
tested what happens if startup fails or the card stops responding.

Windfall now recovers memory after an interrupted startup. If the
firmware stops responding, it can ask Windows to reset just the card.
If it can't confirm the card has stopped using memory, it keeps that
memory reserved and blocks another attempt in the same driver session.

These tests simulate the card. The new code is separate from both
driver builds. No Windfall driver has run on a physical AX211.
We made a [test-signed copy of the identity probe](../../docs/ax211.md#offline-lab-package).
It can only read the chip identity. Windows does not trust the test certificate.
There is nothing to install. Keep Secure Boot on.

Windfall now uses the [receive decoder](../../docs/ax211.md#offline-receive-decoder)
during simulated AirDrop transfers. We also tested how it handles a queue
of packets after startup, including duplicate and damaged entries.
It has no connection to the physical card yet.

## What works in the simulator

Two virtual radios on one PC completed [50 consecutive round trips](../../docs/ax211-simulation.md#receive-decoder-verification-on-windows-x64)
with the new receive decoder. Every file came back intact.
The earlier simulator also handled a 1 GiB file.
When we interrupted a transfer, Windfall removed the partial copy.
These results don't predict real Wi-Fi speed.

The [startup tests](../../docs/ax211.md#startup-memory-and-events) also
covered 58 ways memory allocation could fail and 7,776 sequences of
events, including late replies and cancellation. All passed in software.
We still need to verify that the physical card can start, exchange data
with an iPhone and keep your normal Wi-Fi connection working.

## Check a PC without changing Wi-Fi

Run `WindfallAx211Check.exe` as a normal Windows user. It checks Windows
device information and reports whether the matching card is connected.
It doesn't scan nearby networks, display your network name, or change
your connection.

A match means the PC has the research target. It says nothing about radio
operation. A different AX211 can have a different device ID. Even if the
card is disconnected, leave the Intel driver installed.

## Keep a recovery copy

After a Windows update, use the [backup tool](../../docs/ax211.md#local-driver-backup)
with `-VerifyOnly` to compare your saved ZIP with the installed Intel driver.
It checks the files without extracting them or changing your backup.
If the driver version changed, make a new backup and keep the old one.
Keep both local. They contain no Wi-Fi passwords.

## What the offline check tells you

Developers can use `--inspect-pair` to verify two local files without
checking the PC. The files contain four possible radio profiles. The
checker cannot tell which one your PC needs. It never applies a profile
or loads firmware. You don't need these files for the normal PC check.
See the [development notes](../../docs/ax211.md) for commands and results.

**Keep the manufacturer's driver installed.** The research driver
has no Microsoft signature. Replacing
Intel's driver would remove normal Wi-Fi on that card. Leave Secure Boot
and driver signature enforcement enabled.
