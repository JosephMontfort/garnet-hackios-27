# Third-Party Notices & Open-Source Attribution

This repository builds on and adapts components from the following open-source projects.
All upstream copyright notices and license terms remain in their respective source files.

## `melvincarroz/ios-hyper`
- **Repository:** https://github.com/melvincarroz/ios-hyper
- **Commits:**
  - `0d349c3ffd359b0ffee063f9adaa089a8a6215af` (App Store & IPA installer)
  - `4dbb3f7b6ff553384b5c975c0bd270c3c9ecd247` (Cellular, CallKit calls, status bar, IMS DCM/RTP/ND & IPA filter rules)
  - `49d6b601854a8d7ea9f2c73779aef688faeb70a6` (Front-camera Face ID engine & UI, ISP AWB/AE & camera preview/photo fixes)
- **License:** MIT (`LICENSES/preferred/MIT`)
- **Adapted / ported files:**
  - *App Store & IPA installer (`0d349c3`):*
    - `components/installer/installerd.m` — Root IPA installer daemon (bypasses `installd`, disables `Extensions/` as `Extensions.hakios-off` to prevent `lsd` crash loops, registers via `LSApplicationWorkspace` + `MobileContainerManager`).
    - `components/installer/installerd.entitlements` — Entitlements for `installerd`.
    - `components/installer/sb_installer.m` — SpringBoard Home Screen edit-mode `+` menu hook (`libhakios-installer.dylib`).
    - `components/installer/zipread.h` — Minimal zip/IPA `Info.plist` reader shared by `installerd` and `sb_installer.m`.
    - `components/store/hakios_get.m` — App Store `ASDPurchaseManager` / `ASDAppQuery` hook (`libhakios-storeget.dylib`).
    - `components/store/hakios_account.m` — App Store account sheet UI (legacy helper; superseded by on-device zero-Mac Apple ID flow in `components/apple-id/zero-mac/`).
    - `components/store/hakios_store_ui.h` — Shared UI declarations for `hakios_get.m` and `hakios_account.m`.
    - `components/store/fullfsync.c` — Plain-arm64 `F_FULLFSYNC` / `F_BARRIERFSYNC` → `fsync()` interposer (`libhakios-fullfsync.dylib`) for Go tools on HakiOS APFS.
    - `darwin/userland/inj26.sh` & `darwin/userland/root26-darwin.sh` — Build and launchd integration (`com.ioshyper.installerd`).
  - *Cellular, CallKit voice calls, status bar & IMS (`4dbb3f7`):*
    - `components/calls/inject_calls.m` — `libhakios-calls.dylib` injected into `callservicesd`, `InCallService`, `MobilePhone`, and `SpringBoard` (`CXInProcessCallSource` `"com.apple.coretelephony"` bridge over `/dev/hakios-voice`, dialer UI hooks, earpiece/speaker route selection).
    - `components/cellular/cellular.m` — `libhakios-cellular.dylib` injected into `SpringBoard`, `Preferences`, and `MobilePhone` (Control Center cellular data toggle, capabilities, operator/airplane hooks).
    - `components/statusbar/sb_cellular.c` — Cellular signal bars and RAT badge rendering linked into `libhakios-sb.dylib`.
    - `components/common/hakios_text.h` — Shared string/text helpers used by `components/cellular/cellular.m`.
    - `drivers/board/apn.h` — Carrier APN fallback table and QMI WDS call-end refusal classifier (extended for Garnet carriers such as Reliance Jio `405-869` `jionet`).
    - `drivers/board/ipa_filter_android.h` — QMI IPA `0x37` (`INSTALL_FILTER_RULE_EX`) IPv6 link-local/multicast filter rule payload for the modem IMS PDN.
    - `drivers/board/mpss.c` & `drivers/board/cell.c` — Single-SIM adaptations for `WDS_BIND_SUBSCRIPTION (0x00af)`, named-APN TLVs, `QMI_VOICE`/`IMSA`/`IMSS` & `/dev/hakios-voice`, `IMS_DCM (0x302)` / `IMS_RTP (0x28)` PDN server, IPv6 Neighbor Discovery (DAD/RS/NA) on mux 2, and IPA `0x4e`/`0x37` messages.

  - *Dynamic Island (`island=2556|2622|2796|2868`, opt-in), Software Passcode & Front-Camera Face ID (`49d6b60`):*
    - `kernel/patches/0004-mach.patch` — `OSKext::handleRequest()` `#if defined(ARM64_BOARD_CONFIG_BCM2837)` guard returning `kOSKextReturnNotPrivileged` when `!iokitDaemonAvailable()` (prevents `driverkitd` panic on iOS 27 Settings).
    - `components/island/sb_island.m` — `libhakios-island.dylib` injected into `SpringBoard` (Dynamic Island window level, black idle pill, HDR gain-map suppression, proud-lock animation fallback; adapted to stay dormant unless `island=2556|2622|2796|2868` is passed, with a 3072-byte `kern.bootargs` buffer).
    - `arch/arm64/boot/src/devicetree.c` & `arch/arm64/boot/src/run.c` — Opt-in `island=2556|2622|2796|2868` boot-arg setting `/product` `artwork-device-subtype`, `artwork-scale-factor=3`, `display-corner-radius`, `product-name`, `product-description`, and `/chosen` `display-size`/`display-scale` while keeping default iPhone12,1 (`828x1792 @ 2x`) when omitted.
    - `components/passcode/passcode.m` — `libhakios-passcode.dylib` injected into `SpringBoard` and `Preferences` (software PBKDF2-HMAC-SHA512 lock-screen passcode stored in `/var/mobile/Library/Preferences/com.hakios.passcode.plist`; exports `EnablePasscodeUnlockByFace` for `libhakios-faceid.dylib`; includes `nopin=1` escape hatch with 3072-byte `kern.bootargs` buffer and 6-crash safety fallback). Modeled on **FakePass** by alexia (MIT).
    - `components/faceid/faceunlockd.m`, `components/faceid/faceid.m`, `components/faceid/com.ioshyper.faceunlockd.plist`, `components/faceid/faceunlockd.entitlements` — Front-camera Face ID root daemon (`faceunlockd`, using `/dev/hakios-camera` + Vision `VNCreateFaceprintRequest`) and `libhakios-faceid.dylib` (SpringBoard lock-screen unlock & Settings Face ID enrollment pane); adapted `shrink()` in `faceunlockd.m` to honor `hakios_camera_frame.upside_down` for Garnet's inverted `OV16A1Q` front sensor.
    - `external/lib.sh`, `external/faceid/build.sh`, `external/faceid/fetch-from-ipsw.py` — Build recipe to extract iOS 16.5 Vision CPU face model weights (`Vision.framework`) for `mkimage26.py`.
    - `darwin/userland/mg_extra.c`, `darwin/userland/inj26.sh`, `darwin/userland/root26-darwin.sh`, `darwin/tools/select-system.py`, `darwin/tools/mkimage26.py`, `components/metal/{arcturus,plugin}/plugin/HakiosMetalCA.m` — `PearlIDCapability` MobileGestalt key (`8olRm6C1xqr7AJGpLRnpSw`), build/launchd/inject wiring, Vision face model retention, and `faceunlockd` Metal allowlist (`HM_SHOWN`).
    - `components/video/src/vtparavirt.c`, `external/openh264/build.sh` — VideoToolbox paravirtual H.264 encoder bridge (`libhakios-videoenc.dylib`, adapted with `HAKIOS_VTPV_ENC_ONLY` standalone mode) and Cisco OpenH264 static build script for real-time camera video recording, Live Photos, and ReplayKit screen recording.
    - `components/camera/src/{camera_device.c,inject_camera_app.c}` — Multi-sensor back-camera ultrawide zoom switching (`0.5x` ↔ `1x` with hysteresis and `CAMZoomControl` / `CAMZoomPoint` label hooks).
    - `components/camera/src/{camera_isp.c,camera_isp.h,inject_camera_app.c,inject_capture.c}` — Fast-converging AWB (`wb_started` / `wb_sequence`), AE `asked_wait`/digital-gain fallback, preview sublayer `sized_here` tracking, and `BWStillImageScalerNode` `FinalCropRect` de-cropping.

> **External runtime prerequisites (NOT vendored in this repository):**
> Front-camera Face ID (`faceunlockd`) requires iOS 16.5 Vision CPU face model weights fetched via `external/faceid/build.sh` (or `FACEID_V165=DIR`) when building the system image with `mkimage26.py`.
> Local IPA sideloading (`installerd` + `sb_installer.m`) and on-device zero-Mac Apple ID sign-in (`hakios-anisetted` + `apple-auth v0.1.7` + `mbedtls v3.6.2`) do not require a Mac or pre-exported snapshot.

## `oosexgang/hakios-xnu-kernel`
- **Repository:** https://github.com/oosexgang/hakios-xnu-kernel
- **Commit:** `af2c28996adea7dabcc63fe323a8170e1e8b9dd`
- **License:** MIT (`LICENSES/preferred/MIT`)
- **Usage:** Reference for XNU/Darwin bring-up patterns and platform code.

## `UniXNU`
- **Repository:** https://github.com/UniXNU/UniXNU
- **Commit:** `62815157e9bd44a910fa8c727ad0f631d834796f`
- **License:** BSD-2-Clause-Patent
- **Usage:** Reference for iOS 26/27 bring-up, kernel patches, and hardware bring-up documentation.

## `cisco/openh264`
- **Repository:** https://github.com/cisco/openh264
- **Version / Commit:** `v2.7.0` (`1bca62311e447fd9c39fc93de2c4b96cd5ce971c`)
- **License:** BSD-2-Clause (`LICENSE` fetched at build time by `external/openh264/build.sh`)
- **Usage:** Static ARM64 NEON H.264 encoder (`libopenh264.a`) linked into `libhakios-videoenc.dylib` (`components/video/src/vtparavirt.c`). Not vendored in this repository; fetched and compiled by `external/openh264/build.sh`.

## `GIT-LINCC/nx789j-hakios-ios26`
- **Repository:** https://github.com/GIT-LINCC/nx789j-hakios-ios26
- **Commits:** `f8cc6634`, `f153b34b`
- **Usage:** Architectural reference for persistent rootless `/var/jb` restore unlink-before-open semantics (`init/var_store.c`) and `otp16 || mid60` SHA-1 self-2FA generation (`components/apple-id/zero-mac/self2fa_core.h`).

## `iola1999/hackios-redmi-k90-annibale`
- **Repository:** https://github.com/iola1999/hackios-redmi-k90-annibale
- **Commit:** `ef241071`
- **Usage:** Architectural reference for tweak loader process denylist and Substrate/ElleKit `Filter` plist matching (`components/tweaks/tweaks_filter_core.h`, `components/tweaks/inject_tweaks.c`).

## `buhuo666/xiaomi-pad5-nabu-ipad-os` & `wh1stl3/UniXNU-enuma`
- **Repositories:** https://github.com/buhuo666/xiaomi-pad5-nabu-ipad-os (`53644cf`), https://github.com/wh1stl3/UniXNU-enuma (`1e2e2987`)
- **Usage:** Architectural reference for the kernel `/dev/hakios_fp` FairPlay pager design (`drivers/board/hakios_fairplay.c`, `drivers/board/hakios_fairplay_core.h`, `kernel/patches/0008-fairplay-pager.patch`).

## Rootless Ecosystem References (Procursus / Sileo / ElleKit)
- **Usage:** Referenced as target runtime layout under `/var/jb` (Procursus bootstrap, Sileo package manager, ElleKit `libellekit.dylib` tweak injector fallback in `components/tweaks/tweak_test.c` and `Filter` matching). Not vendored in this repository.

## `akshaynexus/OneiOS`
- **Repository:** https://github.com/akshaynexus/OneiOS
- **PRs:** `#626`, `#697` (`4724efa8`), `#702` (`b0a58474`)
- **Usage:** Architectural reference for iOS 27.3 App Store sign-in and purchase compatibility (`components/apple-id/zero-mac/{redwood_anisette_util.h,inject_store27.m,hakios_anisetted.mm}`): consistent `Configurator/2.21` UA on `/auth/v1/native` for App Store vs `MacAppStore` `dt:1` on `/auth/v1/native/fast` for Music, stripping `X-Apple-I-MD-LU` on Configurator `/auth/v1/native`, `+[AMSDevice deviceGUID]`/`uniqueDeviceId` alignment via `/identity`, `set_allowsHTTP3:NO` on store processes' `NSURLSession`, `,34` storefront normalization, `reversePushType=1`, bounded 30s/50s front-door drop retries, native iOS UA on non-STDRDL `buylite.itunes.apple.com/buy/v1/confirmBuy` (`#697`), `STDRDL` `buyProduct`/`confirmBuy` → `volumeStoreDownloadProduct` rewrite (dropping `X-Apple-ActionSignature`), `STDQ` empty-`songList` auto-download, `5002` bounded retry, and `AMSURLSession dataTaskWithRequest*` hook selectors (`OneiOSAppleID.mm`, `OneiOSCompatLogic.h`).

## `apple-auth/apple-auth`
- **Repository:** https://github.com/apple-auth/apple-auth
- **Tag / Commits:** `v0.1.7` (`a707587`, `22d0654`, `0572bdb`)
- **License:** MIT
- **Usage:** Static arm64e ADI/Anisette library linked into `/hakios/bin/hakios-anisetted` (fetched at build time by `tools/build-anisette-deps.sh`), including upstream per-DSID Store V1 MD provisioning and `Profile::synchronize` (`midSyncMachine` GrandSlam `hsc 434` recovery).

## `tiann/iauth`
- **Repository:** https://github.com/tiann/iauth
- **Tag / Commits:** `v0.4.3..v0.8.2` (`dc9228b`, `f6ca65c`, `e73f138` PR `#25`, `3e2fb7f` PR `#33`)
- **Usage:** Architectural reference for enabling `AMSAnisette` hooks in `Preferences`, bounded Anisette retry/loop-breaker design, `AMSPurchaseProtocolHandler` response inspection & `"[?]"` account-name replacement in password dialogs (PR `#25`), `AMSPurchaseProtocolHandler` completion `AMSURLAction` diagnostics & `kSynthBuyAssocKey` synthetic `AMSURLResult` (`data`/`object` + `setData:`/`setObject:`) handoff, `buylite.itunes.apple.com` `/buy/v1/confirmBuy` UA alignment & incompatibility fallback detection (PR `#33`), and loopback Configurator session caching + `POST /v1/configurator/acquire` (`ent/download` → `9610` free `MZFinance` purchase → `volumeStoreDownloadProduct` → `/r/redownload`) with `me.majd.ipatool` client header, `country_code_for_storefront`, and MDM iOS `externalVersionId` lookup (`src/idroid_anisetted.mm`, `src/auth_compat.mm`).

## `hyperion-cs/appleseum`
- **Repository:** https://github.com/hyperion-cs/appleseum
- **Commit:** `9122070`
- **License:** Apache-2.0 (`LICENSES/other/Apache-2.0`)
- **Usage:** Zero-VM FairPlay enrollment algorithm and protocol constant tables adapted in `components/apple-id/zero-mac/{redwood_fp_enroll.cpp,redwood_fp_enroll.h,redwood_fp_enroll_assets.h}`.

## Additional License Texts
- **GPL-3.0:** [`LICENSES/other/GPL-3.0`](LICENSES/other/GPL-3.0)
- **Apache-2.0:** [`LICENSES/other/Apache-2.0`](LICENSES/other/Apache-2.0)
