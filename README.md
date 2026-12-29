<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/banner-dark.png">
  <img src="assets/banner-light.png" width="100%" alt="Windfall: share files between your PC and iPhone four ways, nothing to install on the phone">
</picture>

# Windfall

[![Release status](https://img.shields.io/badge/release-unreleased-007ec6)](https://github.com/UvejsGj/Windfall/releases)
[![GitHub release asset downloads](https://img.shields.io/badge/downloads-0-97ca00)](https://github.com/UvejsGj/Windfall/releases)
[![CI not configured](https://img.shields.io/badge/CI-not%20configured-lightgrey?logo=github&logoColor=white)](https://github.com/UvejsGj/Windfall/actions)
[![Windows 10 and 11](https://img.shields.io/badge/platform-Windows%2010%20%7C%2011-0078d4)](docs/technical-guide.md#start-the-windows-app)
[![MIT license](https://img.shields.io/github/license/UvejsGj/Windfall?color=007c65)](LICENSE)

<!-- At the first GitHub release, switch the first two badge images to
https://img.shields.io/github/v/release/UvejsGj/Windfall?include_prereleases&label=release
https://img.shields.io/github/downloads/UvejsGj/Windfall/total?label=downloads&color=97ca00
-->

Windfall is an open-source app for sharing photos, videos and other files between your computer and iPhone. **You don't need to install anything on your iPhone.**

## Which version should I use?

| I want to… | Start here | What I need |
|---|---|---|
| Share files over my home Wi-Fi | [Use Safari](https://github.com/UvejsGj/Windfall/tree/phone-page) | A Windows PC and an iPhone on the same trusted network |
| See my PC in the iPhone's AirDrop list | [Try AirDrop on Windows](https://github.com/UvejsGj/Windfall/tree/codex/archer-t2u) | A dedicated TP-Link Archer T2U USB adapter and Bluetooth |
| Receive files on Linux | [Try the Linux receiver](https://github.com/UvejsGj/Windfall/tree/linux) | A compatible Wi-Fi card and some terminal setup |
| Share between two PCs | [Use this version](#share-between-two-pcs) | Windfall running on both computers |

**For most iPhone users, start with Safari.** Scan a QR code on the PC and share files in either direction. Both AirDrop versions are experimental.

## Can I use built-in Wi-Fi for AirDrop on Windows?

**Not yet.** The [Intel AX211 project](https://github.com/UvejsGj/Windfall/tree/codex/ax211-native) is still in development. Two simulated radios on one PC completed 26 round trips with files up to 1 GiB. Real iPhone transfers through the built-in card remain unverified. Keep your Intel driver installed.

## The other versions

Each version lives on its own branch. Click a banner to open it.

<a href="https://github.com/UvejsGj/Windfall/tree/phone-page">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/banners/phone-page-dark.png">
    <img src="assets/banners/phone-page-light.png" width="100%" alt="Phone page: your iPhone and PC, both ways, through Safari and a QR code">
  </picture>
</a>

<a href="https://github.com/UvejsGj/Windfall/tree/codex/archer-t2u">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/banners/archer-t2u-dark.png">
    <img src="assets/banners/archer-t2u-light.png" width="100%" alt="AirDrop preview for Windows through a TP-Link Archer T2U">
  </picture>
</a>

<a href="https://github.com/UvejsGj/Windfall/tree/linux">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/banners/linux-dark.png">
    <img src="assets/banners/linux-light.png" width="100%" alt="Windfall for Linux: receive AirDrop from an iPhone">
  </picture>
</a>

## Share between two PCs

The standard Windows app uses your local network. It won't appear in an iPhone's AirDrop list.

1. Connect both PCs to the same network.
2. [Set up Windfall on Windows](docs/technical-guide.md#start-the-windows-app) and open it on both PCs.
3. Drag a file into Windfall and select the receiving PC.
4. On that PC, check the request and accept it. Look in **Downloads → Windfall**.

## More information

[Technical guide](docs/technical-guide.md) · [Contribute](CONTRIBUTING.md) · [Report a security issue](SECURITY.md)
