<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/banner-dark.png">
  <img src="assets/banner-light.png" width="100%" alt="Windfall for Linux: receive AirDrop from an iPhone on Linux">
</picture>

# Windfall for Linux

Receive photos and files from an iPhone through **Share → AirDrop**. You don't need an app on the iPhone.

**This version is experimental.** Small photos have arrived successfully, but transfers can be slow or fail. Sending from Linux to an iPhone hasn't been verified yet.

**Using Windows?** Try the [Archer T2U preview](https://github.com/UvejsGj/Windfall/tree/codex/archer-t2u) or [share over home Wi-Fi with Safari](https://github.com/UvejsGj/Windfall/tree/phone-page). [Built-in AirDrop on Windows](https://github.com/UvejsGj/Windfall/tree/codex/ax211-native) is still experimental and has only been tested in simulation.

## Before you start

You'll need a [compatible Wi-Fi card](docs/bridge-hardware-setup.md) and a terminal. Setup takes control of the card and can disconnect the computer from Wi-Fi. Finish any downloads first. If you need to stay online, use a separate connection.

## Receive your first photo

1. Follow the [Linux setup guide](docs/technical-guide.md#running-it-on-linux). Start OWL, the Wi-Fi tool, before starting Windfall.
2. Keep the unlocked iPhone nearby with Wi-Fi and Bluetooth on. Set AirDrop to **Everyone for 10 Minutes**.
3. Open a small photo and tap **Share → AirDrop**. Select your computer.
4. Check the request in the terminal and accept it. Look in **Downloads → WinDrop**.
5. Stop Windfall first, then stop OWL. Restore your usual AirDrop visibility.

If your computer doesn't appear, check that [Windfall joined the AirDrop network](docs/technical-guide.md#running-it-on-linux).

[Technical guide](docs/technical-guide.md) · [Test results](docs/technical-guide.md#where-it-stands-with-an-iphone) · [Windows options](https://github.com/UvejsGj/Windfall)
