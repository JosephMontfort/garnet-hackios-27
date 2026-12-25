# HackiOS Garnet

iOS 27.2 (`24B119`, Darwin 27.2 / `xnu-12377.121.6`) dual-boot for **POCO X6 5G (`garnet`, SM7435-AB)** using Android's Dynamic System Updates (DSU) and a PC-free recovery-partition boot manager.

Your Android installation, `boot_a`/`boot_b`, and user data stay untouched. Rebooting or panicking from iOS clears the recovery boot flag (`misc_bcb: v1`) and returns straight to Android.

## Quick Start

1. Open the [latest release](https://github.com/JosephMontfort/garnet-hackios-27/releases/latest) and download:
   - the **KernelSU module `.zip`** (bundles `garnet-ios27-dualboot.img`)
   - **`system.apfs`** (place it in `Download/` or `Download/hackios-xnu-kernel-essentials-27/`)
2. Flash the module `.zip` in **KernelSU** and reboot Android.
3. Open the **HackiOS Garnet** WebUI from KernelSU.
4. Run the setup steps in order:
   1. **Backup Recovery** (one-time verified backup of your stock recovery partition)
   2. **Install / Update System** (writes `system.apfs` into DSU; keeps iOS data when userdata size matches)
   3. **Flash iOS 27** (writes `garnet-ios27-dualboot.img` with your selected options and boot arguments)
   4. **Boot iOS 27** (reboots into recovery to launch iOS 27.2)

To return to Android, simply reboot the phone.

## Runtime Files

Only two files are used on-device:

- **`garnet-ios27-dualboot.img`** — bundled inside the KernelSU module. It contains `BootShim.bin`, the Garnet UEFI firmware image, the appended Android DTB, and an `XNUP` payload holding `loader.efi`, the XNU kernel, `root26-darwin.apfs`, `identity.blob`, and default boot arguments.
- **`system.apfs`** — installed into the Android DSU `system` partition alongside a `userdata_gsi` partition for boot logs and optional persistent `/private/var` storage.

## Hardware Status

| Subsystem | Status | Notes |
|---|---|---|
| Boot / UEFI / DSU / `misc_bcb: v1` | Working | PC-free recovery dual-boot with persistent `/private/var` and multi-bank DRAM (`8 GB -> 5,816 MiB`). |
| Display / GPU (Adreno 710 @ 940 MHz) | Working | 120 Hz output, 4-slot WC zero-copy scanout, UBWC compression, Classic and Arcturus Metal engines. |
| Touch (FT3683G) | Working | Native GPI DMA transport. |
| Wi-Fi (`ath10k/snoc`) | Working | Uses `fw/network` credentials embedded in `root26-darwin.apfs` when configured at build time. |
| Backlight (MIPI DCS) | Working | System brightness slider and `AppleARMBacklight` control. |
| Speaker (ADSP AudioReach + AW88261) | Working | AudioReach playback path active. |
| Microphone (WCD937x + SoundWire) | Partially Working | Captures audio at quiet levels; louder speech still exhibits clipping. |
| Haptics (PM8350B 8 kHz FIFO) | Partially Working | Real-time 8 kHz FIFO ringtone and click playback active with zero underruns; hardening resilience against transient SPMI drops. |
| UI Latency / Idle Stalls | Partially Working | Active interaction is responsive; memory pressure from cached downloaded assets and remaining idle stalls are being addressed. |
| Cellular (MPSS) | Pending | Modem boots and raises handover and initial GLINK/SMP2P doorbells; ready handshake and ring transport are not yet active. |
| Bluetooth (WCN3990 UART) | Pending | UART loopback and power rails come up; controller replies are not yet received. |
| Camera | Pending | Power/clock and sensor probing only; no capture pipeline yet. |

## Credits & License

- **XNU kernel modifications, `userland/`, `arch/arm64/boot/`, and `kernel/deps/`:** Apple Public Source License 2.0 ([`LICENSES/other/APSL-2.0`](LICENSES/other/APSL-2.0)).
- **Tooling, device trees, `workbench/`, and documentation:** MIT License ([`LICENSES/preferred/MIT`](LICENSES/preferred/MIT)).
- **Embedded third-party libraries:** `libdeflate` (MIT) and `libzbitmap` (MIT, dual-licensed GPL-2.0+ OR MIT).
- **Upstream & community projects:**
  - [`oosexgang/hakios-xnu-kernel`](https://github.com/oosexgang/hakios-xnu-kernel) (MIT) — XNU/Darwin mobile bring-up patterns and platform code.
  - [`melvincarroz/ios-hyper`](https://github.com/melvincarroz/ios-hyper) (MIT) — `installerd`, Home Screen installer hook, and App Store helper integration.
  - [`UniXNU/UniXNU`](https://github.com/UniXNU/UniXNU) (BSD-2-Clause-Patent) — iOS 26/27 bring-up references and documentation.
  - `frxncyyy/ios-denniz` (APSL-2.0) — Darwin daemon and driver interface findings.

See [`NOTICE.md`](NOTICE.md) and [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) for detailed file-level attribution.

## References

- [`oosexgang/hakios-xnu-kernel`](https://github.com/oosexgang/hakios-xnu-kernel)
- [`melvincarroz/ios-hyper`](https://github.com/melvincarroz/ios-hyper)
- [`rafsanbasunia/ios-garnet`](https://github.com/rafsanbasunia/ios-garnet)
- [`UniXNU/UniXNU`](https://github.com/UniXNU/UniXNU)
- [`UniXNU/UniXNU-sheng`](https://github.com/UniXNU/UniXNU-sheng)
- [`bangprovn/ios-fuxi`](https://github.com/bangprovn/ios-fuxi)
- [`Angelpro09xd/ios-sapphire`](https://github.com/Angelpro09xd/ios-sapphire)
- [`iola1999/hackios-redmi-k90-annibale`](https://github.com/iola1999/hackios-redmi-k90-annibale)
- [`akshaynexus/OneiOS`](https://github.com/akshaynexus/OneiOS)
