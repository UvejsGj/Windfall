<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/banner-dark.png">
  <img src="assets/banner-light.png" width="100%" alt="Windfall AirDrop preview: AirDrop on Windows through a TP-Link Archer T2U">
</picture>

# Windfall for Windows · Built-in Wi-Fi research

**AirDrop through built-in Windows Wi-Fi is still in development.** Keep your Intel driver installed. The [AX211 checker](drivers/ax211/README.md) can identify one version of the card, but it can't make your PC appear on an iPhone.

Already have a Windows AirDrop provider? [Check your setup](docs/windows-awdl.md#check-first) without starting a service or switching Wi-Fi. We haven't verified a provider for the AX211 that works with the existing Windows trust settings.

Two simulated radios on one PC completed [50 consecutive round trips](docs/ax211-simulation.md#transmit-and-receive-verification-on-windows-x64) using the driver's send and receive code. A separate test returned a 1 GiB file intact. The simulator also checks that old packets can't reach a new transfer after sleep. Real transfers through the AX211 still need hardware development and testing.

## Want to send a file today?

- **No spare adapter** — [Use Safari over home Wi-Fi](https://github.com/UvejsGj/Windfall/tree/phone-page). Scan a QR code on a trusted network.
- **Use Share → AirDrop** — [Open the Archer T2U preview](https://github.com/UvejsGj/Windfall/tree/codex/archer-t2u). The steps below apply to that USB version.

## What you need for the USB preview

- A 64-bit Windows PC with Bluetooth and the .NET 8 Desktop Runtime.
- A **dedicated TP-Link Archer T2U** USB Wi-Fi adapter. We've tested only the version with USB ID `2357:011F`.

**Setup changes the Archer's driver.** It can't provide normal Wi-Fi until you [restore the original driver](docs/archer.md#restore-normal-wi-fi). To stay online, use your PC's built-in Wi-Fi or Ethernet.

## Get started

**First time here?** Follow the [setup guide](docs/archer.md#start-without-changing-the-driver) to check your adapter before changing its driver. If you downloaded source code from GitHub, [build the preview first](docs/technical-guide.md#run-the-simulation-first).

**Already set up?** Open **Windfall T2U.cmd** in the extracted preview folder. Keep the iPhone nearby and unlocked with Wi-Fi and Bluetooth on.

## Send a file

**Windows → iPhone**

Turn on PC Bluetooth. Set AirDrop to **Everyone for 10 Minutes** on the iPhone. Drag a file into Windfall, select your phone, confirm the name and accept on the phone. If the phone doesn't appear, press **F5**. Restore your usual visibility afterward.

**iPhone → Windows**

Open a photo or file, tap **Share → AirDrop**, then choose your PC. Accept only the request you expect. Look in **Downloads → Windfall**.

## How well does it work?

Start with a small file. On our test PC and iPhone, a photo and a short video opened on the phone. Sending a 105 MB ZIP took 3 minutes 42 seconds in Preview 11. Speed varies, so keep the original until you've checked the copy.

If a send breaks, Windfall looks for nearby devices again. **Check the phone before sending again.** A file can arrive even if the PC misses the confirmation. Windfall won't resend it on its own.

[Troubleshooting](docs/archer.md#sending-from-windows) · [Measure speed](docs/archer.md#measuring-transfer-speed) · [Technical guide](docs/technical-guide.md) · [All versions](https://github.com/UvejsGj/Windfall)
