# Changelog

All notable releases for **HackiOS Garnet (`garnet`, SM7435-AB)**.

## [v2.0] - 2026-12-31 (iOS 27.3.1 / 24C101)

### Platform / OS
- Switched release baseline exclusively to iOS 27.3.1 (`24C101`, `iPhone12,1` / `n104ap`, plain `arm64e`).
- Added `driverkitd` panic guard in `OSKext::handleRequest()` to prevent Settings crashes on iOS 27.
- Preserved `var_store` migration state and shortened periodic DSU save interval from `600s` to `60s`.
- Enabled dynamic multi-bank DRAM (`mem_banks=2`: `8 GB` → `5,816 MiB`, `12 GB` → `7,833 MiB` capped).

### Cellular / Voice / SMS
- Enabled 5G SA mobile data via MPSS own-image FAT16 loader (strict zero-mixing fallback, `modem_own_image=0` opt-out) and IPA v5.2 / QMAP.
- Added working incoming and outgoing SMS via QMI WMS (`/dev/hakios-sms` + `libhakios-sms.dylib`, GSM 7-bit / UCS-2 / multipart).
- Integrated VoNR / CallKit signaling, Contacts/Recents phone-number reverse lookup, cross-DSP QRTR bridge, and ACDBv3 voice graphs.

### Camera / Video / Torch
- Brought up rear main (`OV64B40`), ultrawide (`IMX355`), and selfie (`OV16A1Q` binned true-Bayer `mode 1`) with Chromatix V3.5.1 ISP, DW9800V AF, and PM6150L torch (`torch=3`).
- Integrated Cisco OpenH264 `v2.7.0` `vtparavirt` encoder (`libhakios-videoenc.dylib`) for video recording, Live Photos, and ReplayKit (`replayd`).
- Added zoom UI hooks (`0.6x`/`1x`/`10x`, `MAX_ZOOM=20`), Q8.8 EV bias, shared per-pin GPIO I2C locking, and staged `S5KHP3` alt-sensor support.

### Audio / Bluetooth
- Fixed WCN3990 Bluetooth A2DP + HFP/SCO audio end-to-end (`BTAudioHALPlugin.driver`, `<= 60 B` SCO fragmentation fix, shared RPMh rail preservation).
- Hardened dual AW88261 speakers, WCD937x SoundWire mic controls (`mic_din1=0 mic_adc_gain=0 mic_hpf=2 mic_vol=72`), and PM8350B 8 kHz FIFO haptics (`haptic_fifo=1`).

### GPU / Display / Thermal / Perf
- Enforced safe per-tile `CP_WAIT_FOR_IDLE` and added `preBlits` hoisting for mid-GMEM-pass UBWC `freshen()` plus glitch telemetry counters.
- Added Adreno 710 DVFS tuning, Stage 1–4 thermal caps (`thermal=3`), 4-slot WC zero-copy scanout, and 60 / 90 / 120 Hz display switching.

### Touch / Input
- Added opt-in **Goodix GT9916S (CSOT)** touchscreen support via `touch_goodix=1` boot-arg with Berlin-D SPI protocol, v1/v2 IC info parsing, subtype-aware PMIC GPIO VDDIO verification, and host tests ([#2](https://github.com/JosephMontfort/garnet-hackios-27/pull/2) by [@sthomsonpl](https://github.com/sthomsonpl); FocalTech `FT3683G` remains default).

### UI / Biometrics
- Added opt-in Dynamic Island spring morph (`island=2556` default), software PBKDF2-HMAC-SHA512 passcode (`nopin=1` escape hatch), and front-camera Face ID unlock with squircle HUD.

### Rootless Jailbreak
- Added persistent `/var/jb` (`Procursus` + `Sileo` + `ElleKit`, `tweaks=0` kill-switch) with unlink-before-open restore semantics.
- Registered `Sileo.app` and `Filza.app` as `User` LaunchServices apps and added a live `kqueue` watcher on `/var/jb/Applications`.

### Dual-Boot Manager v2.0
- Moved to metamodule-free `bin/` layout with static `hakios-dsu-direct` fallback and replaced `action.sh` with detached `post-fs-data.sh` auto-save-log.
- Added 2-step **Clear iOS Data** (`var_store` slot header reset preserving DSU userdata size) and synced defaults to live Garnet `cmdline.conf` (`62` keys, `774` chars).
- Rebuilt in-WebUI **File Picker** with single-pass `find+stat+awk`, 60s disk index cache, lazy `Detected`/`Browse` tabs, in-memory cache, debounced filter, `DocumentFragment` batching, and zero backdrop blur.

### Apple ID / App Store
- Added zero-Mac `hakios-anisetted` (`apple-auth v0.1.7` + `mbedtls v3.6.2` platform entropy), `Configurator/2.21` Apple ID sign-in persistence, zero-VM FairPlay `auto_enroll`, and `/dev/hakios_fp` kernel pager.
- Fixed `appstored` `AppInstallQueue` SIGSEGV, `AMSURLResult` synthetic handoff, `STDRDL` `confirmBuy` rewrite, and added `installcoordinationd`/`installd` diagnostics.

### Known Issues & Untested
- End-to-end App Store `.ipa` install/launch remains **WIP / Beta** (licenses and download URLs succeed, install pipeline under active debugging; local `.ipa` sideloading works).
- Two-way VoNR voice call audio still requires final live carrier validation despite voice graphs and signaling opening cleanly.
- Redmi Note 13 Pro 5G alternate **`S5KHP3` (200 MP)** rear camera sensor is staged in-tree but untested on physical hardware; camera tests were performed on POCO X6 5G (`OV64B40`/`IMX355`/`OV16A1Q`).
- Louder speech on the WCD937x mic can still clip, and the smaller top AW88261 speaker may distort at max gain.
- iOS `27.2` (`24B119`) is no longer maintained on `main`; legacy `v1` release tag remains available for `27.2` users.

## [v1.0] - 2026-12-25 (iOS 27.2 / 24B119)

- Initial public release (`2ebce36`): PC-free recovery dual-boot (`misc_bcb: v1`), display/GPU/touch/backlight, Wi-Fi, dual speakers, mic, haptics, and Dual-Boot Manager v1.0.
