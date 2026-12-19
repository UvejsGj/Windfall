<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/banner-dark.png">
  <img src="assets/banner-light.png" width="100%" alt="Windfall AirDrop preview: AirDrop on Windows through a TP-Link Archer T2U">
</picture>

# Windfall for Windows · AirDrop preview

**Built-in Wi-Fi research branch.** The [Intel AX211 prototype](drivers/ax211/README.md)
can identify one hardware variant. File transfers work between two
[simulated radios](docs/ax211-simulation.md). Real iPhone transfers still need
the [working USB preview](https://github.com/UvejsGj/Windfall/tree/codex/archer-t2u)
described below. Keep the Intel driver installed.

Send files to an iPhone and receive them through **Share → AirDrop**. You don't need an iPhone app or a Linux computer.

## What you need

- A 64-bit Windows PC with Bluetooth and the .NET 8 Desktop Runtime.
- A **dedicated TP-Link Archer T2U** USB Wi-Fi adapter. We've tested only the version with USB ID `2357:011F`.

**Setup changes the Archer's driver.** It can't provide normal Wi-Fi until you [restore the original driver](docs/archer.md#restore-normal-wi-fi). To stay online, use your PC's built-in Wi-Fi or Ethernet.

No spare adapter? [Use Safari over home Wi-Fi](https://github.com/UvejsGj/Windfall/tree/phone-page).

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
