# Windfall on built-in Wi-Fi

The first Windows x64 prototype identifies one Intel AX211 variant.
**You still need the Archer for the working Windfall AirDrop preview.**
The new code has no firmware loader, packet transport or Wi-Fi connection
manager. It cannot put this PC on an iPhone's AirDrop screen.

## Check a PC without changing Wi-Fi

Run `WindfallAx211Check.exe` as a normal Windows user. It reads the present
PCI device list and Windows device status locally. It does not enumerate
Wi-Fi networks, send data or ask Windows to replace a driver.

A match means the PC has the research target. It says nothing about radio
operation. A different AX211 can have a different device ID. See
[development notes](../../docs/ax211.md) for the build and test results.

**Keep the manufacturer's driver installed.** The research driver is
unsigned. Its setup template exists for offline validation. Replacing
Intel's driver would remove normal Wi-Fi on that card. Leave Secure Boot
and driver signature enforcement enabled.
