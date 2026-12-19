# Windfall on built-in Wi-Fi

The Windows checker recognizes one Intel AX211 variant and can verify
two candidate firmware files offline.
**You still need the Archer for the working Windfall AirDrop preview.**
The research driver cannot put this PC on an iPhone's AirDrop screen.

## What works in the simulator

Two virtual radios on the same PC can find each other, send files and
check that every byte comes back intact. We can also interrupt a transfer
and check that Windfall removes the partial copy. The
[software tests](../../docs/ax211-simulation.md) use generated files.
They need no phone, driver installation or changes to Wi-Fi.

The [startup tests](../../docs/ax211.md#startup-memory-and-events) also
simulate running out of memory, receiving a late reply and stopping
during startup. The Windows probe still only reads device information.

## Check a PC without changing Wi-Fi

Run `WindfallAx211Check.exe` as a normal Windows user. It reads the present
PCI device list and Windows device status locally. It does not enumerate
Wi-Fi networks, send data or ask Windows to replace a driver.

A match means the PC has the research target. It says nothing about radio
operation. A different AX211 can have a different device ID.

## What the offline check tells you

Developers can use `--inspect-pair` to verify two local files without
checking the PC. The files contain four possible radio profiles. The
checker cannot tell which one your PC needs. It never applies a profile
or loads firmware. You don't need these files for the normal PC check.
See the [development notes](../../docs/ax211.md) for commands and results.

**Keep the manufacturer's driver installed.** The research driver is
unsigned. Its setup template exists for offline validation. Replacing
Intel's driver would remove normal Wi-Fi on that card. Leave Secure Boot
and driver signature enforcement enabled.
