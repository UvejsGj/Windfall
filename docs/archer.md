# Test the Archer T2U preview

The goal is to send and receive files through the iPhone's **Share → AirDrop**
menu. The Windows USB path still needs a physical iPhone test. The results in
the [README](../README.md#archer-t2u-on-windows) cover software and read-only
hardware detection.

## Start without changing the driver

Run the [build and simulation](../README.md#run-the-simulation-first) first.
The two virtual radios communicate in memory. The second test uses a separate
Rust AirDrop implementation. It accepts files only on the simulated link and
sends the saved copies back over a new TLS connection. These tests bypass
real radio timing, USB initialization, Bluetooth and the iPhone.

Use Windows x64. Only the Archer with USB ID `2357:011F` and the original
`netrtwlanu.inf` Wi-Fi driver is eligible for this switch. Leave Windows
security protections enabled. Windfall and the radio helper run as a normal
user. Only the interactive driver change needs administrator access.

| Read-only command | What to look for |
|---|---|
| `windfall-t2u.exe --probe` | `usbVisible` confirms the USB library sees the adapter. `ready` also requires WinUSB. Neither proves that the radio works. |
| `ArcherSetup.exe --check` | In Wi-Fi mode, the Archer must be disconnected and Windows must offer both driver choices. A restricted environment can prevent these queries. |

If either check fails, pause. Do not select an alternative device or force a
driver. Verify internet access on a separate adapter before proceeding.

## Physical test

1. Stay at the PC with your iPhone. Close Windfall. Only proceed if you are
   comfortable with the reviewed, locally built [setup code](archer-radio.patch).
2. Run `ArcherSetup.exe` as administrator. Confirm the model and type `USB`
   only if the displayed device is correct. The Archer will stay in WinUSB
   mode until restored, including after a reboot. A USB interface identifier
   can remain registered after restoration.
3. Check that the tool confirmed access. Run `--probe` again, then launch
   `Windfall.exe --t2u` as a normal user. Use the matching helper in the same
   directory. No Linux bridge or radio service is used in this mode.
4. Enable Wi-Fi and Bluetooth on the iPhone. Open **Share → AirDrop** for
   a small non-sensitive photo. Watch for **Archer · AWDL sync detected**.
   Sync means the radio observed an AWDL peer. The PC still needs to appear
   in the AirDrop list. Select it and approve only the expected offer on the
   PC. Check the file in `Downloads\Windfall`.
5. To test the reverse direction, choose **Everyone for 10 Minutes** on the
   iPhone and select a small test file in Windfall. The app sends a short
   Bluetooth wake signal. Check the displayed recipient before confirming.
   Names are supplied by peers and do not authenticate them. Restore your
   preferred AirDrop visibility when finished.

Keep enough free space for a temporary compressed copy of outgoing files.
Windfall prepares it before connecting so the upload can include its size
and the transfer ID used in the offer. The temporary file is opened for
deletion when closed. Closing Windfall stops the radio helper.

## Restore normal Wi-Fi

Close Windfall, leave the Archer plugged in, run `ArcherSetup.exe` as
administrator again and enter `RESTORE`. Run `--check` and verify the
original `netrtwlanu.inf` driver. If the adapter reconnects to Wi-Fi, the
disconnected-link guard will stop a new switch. This is expected.

If restoration fails, use Device Manager to check the hardware ID
`USB\VID_2357&PID_011F`. On that device only, choose **Update driver →
Browse my computer → Let me pick** and select the compatible TP-Link
Wireless USB Adapter driver. If it is missing, stop. Leave the Intel
adapter and the Windows Driver Store intact.

## Source

The [patch](archer-radio.patch) adapts
[WinDrop at 45a2590](https://github.com/khy1414khy/WinDrop/tree/45a25904e599caec3cc8c39058e9fcad154f018f)
under GPL-2.0-only. Changes made on 14 December 2026 include the radio
helper, the interactive setup tool, driver checks, simulated endpoints
and the connection between the Rust and .NET processes. Apply the patch
to a clean checkout of that commit. Both programs must use protocol 2.
