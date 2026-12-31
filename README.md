# HackiOS Garnet

iOS **27.3.1 (`24C101`, `iPhone12,1` / `n104ap`, plain `arm64e`)** dual-boot for **POCO X6 5G / Redmi Note 13 Pro 5G (`garnet`, SM7435-AB)** using Android Dynamic System Updates (DSU) and a PC-free recovery-partition boot manager.

Your Android installation, `boot_a`/`boot_b`, and user data stay untouched. Rebooting or panicking from iOS clears the recovery boot flag (`misc_bcb: v1`) and returns straight to Android.

> **Release line:** `v2.0` targets **iOS 27.3.1 (`24C101`)** exclusively. Legacy **iOS 27.2 (`24B119`)** builds remain available under the `v1` release tag and are no longer maintained on `main`.

## Quick Start

1. Download the latest release from [GitHub Releases](https://github.com/JosephMontfort/garnet-hackios-27/releases/latest):
   - **`HackiOS-Garnet-v2.0.zip`** (KernelSU / Magisk / APatch module — bundles `garnet-ios27-dualboot.img`)
   - matching iOS **`27.3.1 (24C101)` `system.apfs`** (place it in `Download/` or select any file directly with the in-WebUI **Choose File** picker)
2. Flash the module `.zip` in **KernelSU** (or Magisk/APatch) and reboot Android.
3. Open the **HackiOS Garnet** WebUI.
4. Run the setup steps in order:
   1. **Backup Recovery** (one-time verified backup of your stock recovery partition)
   2. **Install / Update System** (writes `system.apfs` into DSU; keeps iOS data when userdata size matches)
   3. **Flash iOS 27** (writes `garnet-ios27-dualboot.img` with your selected options and boot arguments)
   4. **Boot iOS 27** (reboots into recovery to launch iOS 27.3.1)

To return to Android, reboot the phone. Boot logs are automatically saved to `Download/` on the next Android boot via a detached `post-fs-data.sh` worker (or manually via **Save Boot Log**).

## Runtime Files

- **`garnet-ios27-dualboot.img`** — bundled inside the module `.zip`. Contains `BootShim.bin`, Garnet UEFI firmware, appended Android DTB, and an `XNUP` payload holding `loader.efi`, the XNU 12377 kernel, `root26-darwin.apfs`, `identity.blob`, and default boot arguments.
- **`system.apfs`** — installed into the Android DSU `system` partition alongside a `userdata_gsi` partition for boot logs and optional persistent `/private/var` (+ `/var/jb`) storage.

## Hardware Status (`iOS 27.3.1 / 24C101`)

| Subsystem | Status | Notes |
|---|---|---|
| Boot / UEFI / DSU / `misc_bcb: v1` | Working | PC-free recovery dual-boot, automatic return-to-Android guard, `60s` `var_store` persistence, `driverkitd` panic guard (`OSKext::handleRequest`). |
| RAM (`8 GB` / `12 GB` multi-bank) | Working | Dynamic multi-bank DRAM (`mem_banks=2`: `8 GB` → `5,816 MiB`, `12 GB` → `7,833 MiB` capped). |
| Display & GPU (`Adreno 710 @ 940 MHz`) | Working | 60 / 90 / 120 Hz selector (`60 Hz` default), 4-slot WC zero-copy scanout, UBWC, Arcturus Metal engine with per-tile WFI safety & `preBlits` hoisting, DVFS + Stage 1–4 thermal caps (`thermal=3`). |
| Touch, Buttons & Backlight | Working | FT3683G native GPI DMA touch (default); opt-in **Goodix GT9916S (CSOT)** support via `touch_goodix=1` ([#2](https://github.com/JosephMontfort/garnet-hackios-27/pull/2) by [@sthomsonpl](https://github.com/sthomsonpl)); side-button wake fix; MIPI DCS brightness slider (`AppleARMBacklight`). |
| Wi-Fi (`ath10k/snoc`) | Working | Verified 5 GHz STA; requires `HAKIOS_WIFI_NETWORK` secret embedded at build time (or `fw/network`). |
| Bluetooth (`WCN3990` UART) | Working | A2DP + HFP/SCO audio working end-to-end (`BTAudioHALPlugin.driver`, `<= 60 B` SCO fragmentation fix). |
| Speakers (`AW88261`) | Working | Dual AudioReach `TDM_SINK` playback; smaller top speaker may distort at max gain without DSP protection (try lower volume / `sound_gain=0` if heard). |
| Microphone (`WCD937x` + SoundWire) | Partial | Captures audio cleanly at normal/quiet levels; louder speech can still clip. |
| Haptics (`PM8350B`) | Working | 8 kHz FIFO streaming enabled by default (`haptic_fifo=1`), with Pattern 1 Normal fallback selectable in WebUI. |
| Cellular / 5G SA Data (`MPSS` + `IPA v5.2`) | Working | Jio True5G SA registered (`405-869`), dual-stack IPv4/IPv6, MPSS own-image loader with zero-mixing FAT16 fallback (`modem_own_image=0` opt-out). |
| SMS (Incoming & Outgoing) | Working | Verified end-to-end via QMI WMS (`/dev/hakios-sms` + `libhakios-sms.dylib`, GSM 7-bit, UCS-2, multipart). |
| VoNR / CallKit Voice Calls | Partial / WIP | CallKit signaling (`QMI_VOICE`/`IMSA`/`IMSS`), Contacts/Recents lookup, and AudioReach voice graphs (`RX_HANDSET`/`TX_HANDSET`, 16 kHz WB gains) open cleanly; full two-way voice audio still needs final live carrier validation. |
| Camera, Video & Torch | Partial | Rear main (`OV64B40`), ultrawide (`IMX355`), and selfie (`OV16A1Q` binned true-Bayer `mode 1` `2304x1728`) with Chromatix V3.5.1 ISP, DW9800V AF, PM6150L torch (`torch=3`), and OpenH264 `vtparavirt` video recording. Tested on **POCO X6 5G**; alternate Redmi Note 13 Pro 5G **`S5KHP3` (200 MP)** sensor support is staged but **untested on hardware**. |
| Dynamic Island, Passcode & Face ID | Working | Opt-in Dynamic Island (`island=2556` default), software PBKDF2-HMAC-SHA512 passcode (`nopin=1` escape hatch), front-camera Face ID unlock & squircle HUD (requires iOS 16.5 Vision weights in `system.apfs`). |
| Rootless Jailbreak (`/var/jb`) | Working | Persistent `/var/jb` (`Procursus` + `Sileo` + `ElleKit`, `tweaks=0` kill-switch), `Sileo` & `Filza` `User` LaunchServices registration, live `kqueue` watcher on `/var/jb/Applications` (no reboot needed). |
| Dual-Boot Manager (`v2.0`) | Working | Metamodule-free `bin/` + `hakios-dsu-direct` fallback, detached `post-fs-data.sh` auto-save-log, 2-step **Clear iOS Data**, fast single-pass **File Picker** (60s cache, lazy tabs, filter, zero blur), synced `cmdline.conf` defaults. |
| Zero-Mac Apple ID Sign-In | Working | On-device `hakios-anisetted` (`apple-auth v0.1.7` + `mbedtls v3.6.2` platform entropy), `Configurator/2.21` `/auth/v1/native` login, session persistence, and zero-VM FairPlay `auto_enroll` verified on live hardware (including brand-new Apple ID). |
| App Store App Install | **WIP / Beta** | Free-app licenses (`songs=1 sinfs=1`) and `/dev/hakios_fp` kernel pager work, but **end-to-end App Store `.ipa` install/launch is still actively being debugged**. Local `.ipa` sideloading via `installerd` works. |

## Useful Boot-Arg Options & Opt-Outs

- `touch_goodix=1` — enable experimental **Goodix GT9916S (CSOT)** touchscreen driver (FocalTech `FT3683G` stays default)
- `tweaks=0` — disable rootless `/var/jb` tweak loading
- `fp_pager=0` (or `hakios_fp_pager=0`) — keep `/dev/hakios_fp` inactive without hooking `text_crypter`
- `modem_own_image=0` — disable MPSS own-image FAT16 loader
- `nopin=1` — bypass software passcode lock screen

## Credits & License

- **XNU kernel modifications, `userland/`, `arch/arm64/boot/`, and `kernel/deps/`:** Apple Public Source License 2.0 ([`LICENSES/other/APSL-2.0`](LICENSES/other/APSL-2.0)).
- **Tooling, device trees, `workbench/`, and documentation:** MIT License ([`LICENSES/preferred/MIT`](LICENSES/preferred/MIT)).
- **Additional license texts:** [`LICENSES/other/GPL-3.0`](LICENSES/other/GPL-3.0), [`LICENSES/other/Apache-2.0`](LICENSES/other/Apache-2.0).
- **Contributors:** [@sthomsonpl](https://github.com/sthomsonpl) ([PR #2](https://github.com/JosephMontfort/garnet-hackios-27/pull/2) — Goodix GT9916S CSOT touchscreen support).
- **Upstream & community projects:** [`oosexgang/hakios-xnu-kernel`](https://github.com/oosexgang/hakios-xnu-kernel), [`melvincarroz/ios-hyper`](https://github.com/melvincarroz/ios-hyper), [`akshaynexus/OneiOS`](https://github.com/akshaynexus/OneiOS), [`tiann/iauth`](https://github.com/tiann/iauth), [`apple-auth/apple-auth`](https://github.com/apple-auth/apple-auth) (`v0.1.7`), [`hyperion-cs/appleseum`](https://github.com/hyperion-cs/appleseum) (`Apache-2.0`), [`cisco/openh264`](https://github.com/cisco/openh264) (`v2.7.0`), [`GIT-LINCC/nx789j-hakios-ios26`](https://github.com/GIT-LINCC/nx789j-hakios-ios26), [`iola1999/hackios-redmi-k90-annibale`](https://github.com/iola1999/hackios-redmi-k90-annibale), [`buhuo666/xiaomi-pad5-nabu-ipad-os`](https://github.com/buhuo666/xiaomi-pad5-nabu-ipad-os), [`wh1stl3/UniXNU-enuma`](https://github.com/wh1stl3/UniXNU-enuma), [`UniXNU/UniXNU`](https://github.com/UniXNU/UniXNU), `frxncyyy/ios-denniz`, and FakePass by alexia.

See [`NOTICE.md`](NOTICE.md) and [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) for detailed file-level attribution.
