# Third-Party Notices & Open-Source Attribution

This repository builds on and adapts components from the following open-source projects.
All upstream copyright notices and license terms remain in their respective source files.

## `melvincarroz/ios-hyper`
- **Repository:** https://github.com/melvincarroz/ios-hyper
- **Commit:** `0d349c3ffd359b0ffee063f9adaa089a8a6215af`
- **License:** MIT (`LICENSES/preferred/MIT`)
- **Adapted / ported files:**
  - `components/installer/installerd.m` — Root IPA installer daemon (bypasses `installd`, disables `Extensions/` as `Extensions.hakios-off` to prevent `lsd` crash loops, registers via `LSApplicationWorkspace` + `MobileContainerManager`).
  - `components/installer/installerd.entitlements` — Entitlements for `installerd`.
  - `components/installer/sb_installer.m` — SpringBoard Home Screen edit-mode `+` menu hook (`libhakios-installer.dylib`).
  - `components/installer/zipread.h` — Minimal zip/IPA `Info.plist` reader shared by `installerd` and `sb_installer.m`.
  - `components/store/hakios_get.m` — App Store `ASDPurchaseManager` / `ASDAppQuery` hook (`libhakios-storeget.dylib`).
  - `components/store/hakios_account.m` — App Store account sheet forwarding Apple ID sign-in to `installerd` (`ipatool` session).
  - `components/store/hakios_store_ui.h` — Shared UI declarations for `hakios_get.m` and `hakios_account.m`.
  - `components/store/fullfsync.c` — Plain-arm64 `F_FULLFSYNC` / `F_BARRIERFSYNC` → `fsync()` interposer (`libhakios-fullfsync.dylib`) for Go tools (`ipatool`, `unfairplay`) on HakiOS APFS.
  - `darwin/userland/inj26.sh` & `darwin/userland/root26-darwin.sh` — Build and launchd integration (`com.ioshyper.installerd`).

> **External runtime prerequisites (NOT vendored in this repository):**
> App Store downloads via `hakios_get.m` / `installerd` require the user's own `ipatool` arm64 binary, `unfairplay` binary (https://github.com/DrWhax/unfairplay), and a personal `enrollment.snapshot` exported from an Apple-silicon Mac signed into the user's Apple ID. Local IPA sideloading (`installerd` + `sb_installer.m`) works without those tools.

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
