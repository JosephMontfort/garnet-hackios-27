#!/bin/bash
# Our libraries for iOS 26/27, arm64e, into $OBJ (darwin/userland/env.sh): the ones the kernel inserts into
# a few processes (etc/inject.conf of the small image), and the audio server's output device.
# BUILD: the iOS build they are for (23G90 = 26.6.2, 24B119 = 27.2); default: the unpacked IPSW's.
set -e
RN=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=env.sh
source "$RN/userland/env.sh"
sed_inplace() {
	if [ "$(uname -s)" = Darwin ]; then sed -i '' "$@"; else sed -i "$@"; fi
}
BUILD=${BUILD:-$(python3 -c "import plistlib, sys; print(plistlib.load(open(sys.argv[1], 'rb'))['ProductBuildVersion'])" "$IOS/BuildManifest.plist")}
O=$OBJ
mkdir -p "$O" "$O/src"
cp "$US"/src/*.c "$O/src/"
cp "$US"/src/*.h "$O/src/"
cp -R "$US/src/board" "$O/src/"    # (the headers the libraries share with the kernel's drivers: board/input.h, ...)
# SpringBoard's methods that are replaced, at the build's addresses: only those whose code was read and
# found to do the same as on 16.5 (inject_sb.c checks each against the address it expects and leaves a
# method alone otherwise).
#   -[SBLockdownManager _setupActivationState]: the activation state an int at +8, 2 = activated
#   -[SBSetupManager _setSetupRequiredReason:]: the reason kept at +8, 0 = no setup assistant
#   +[XBApplicationSnapshotManifestImpl _outputFormatForSnapshot:]: 0 PNG, 1 ATX (ASTC, compressed on the processor),
#     3 JPEG, chosen by two flags of the device and the snapshot's opacity, as on 16.5
#   -[SBLockHardwareButton longPress:]: the side button's long press (Siri), given the gesture recognizer, as on 16.5
#   -[SBPolicyAggregator _allowsCapabilityPosterSwitcherWithExplanation:] (16.5's SBMainDisplayPolicyAggregator): a BOOL
#     and the explanation through its pointer, as on 16.5; on 27.2 the switcher is offered (HAKIOS_POSTER_SWITCHER=1):
#     with PosterBoard a launch angel again (mkimage26.py) it opens, where 16.5's is black
SB_DEFS=()
SB_SWITCHER_OVERLAY='' SB_RING_LEVEL='' SB_SIRI_PREWARM=''
case $BUILD in
23G90)	SB_ACTIVATION=0x22450fdc0 SB_SETUP=0x224675b68 SB_SNAPSHOT_FORMAT='' SB_LONG_PRESS='' SB_POSTER='' ;;
24B119)	SB_ACTIVATION=0x2274356b8 SB_SETUP=0x22757d3fc SB_SNAPSHOT_FORMAT=0x2b42c8d38 SB_LONG_PRESS=0x227922350 SB_POSTER=0x2272817c4 SB_DEFS=(-DHAKIOS_IOS27) ;;   # 27.2: the reason at +0x38 now; the hook passes 0 on
24C101)	SB_ACTIVATION=0x22ac0cc04 SB_SETUP=0x22ad7bbb4 SB_SNAPSHOT_FORMAT=0x2bab10d38 SB_LONG_PRESS=0x22b20e5b0 SB_POSTER=0x22aa235c8 SB_SWITCHER_OVERLAY=0x22aa4a9b4 SB_RING_LEVEL=0x22a4e1c3c SB_SIRI_PREWARM=0x229e54a84 SB_DEFS=(-DHAKIOS_IOS27 -DHAKIOS_IOS27_24C101) ;;   # 27.3.1 (iPhone12,1 / n104ap): verified from DSC (state +8, reason +0x38)
*)	echo "inj26.sh: no SpringBoard addresses for $BUILD: those hooks will be left alone" >&2
	SB_ACTIVATION='' SB_SETUP='' SB_SNAPSHOT_FORMAT='' SB_LONG_PRESS='' SB_POSTER='' ;;
esac
[ -z "$SB_ACTIVATION" ] || sed_inplace -e "s/0x1c4bc8dfcUL/${SB_ACTIVATION}UL/" -e "s/0x1c4cdd3a4UL/${SB_SETUP}UL/" "$O/src/inject_sb.c"
[ -z "$SB_SNAPSHOT_FORMAT" ] || sed_inplace -e "s/0x1f1c91480UL/${SB_SNAPSHOT_FORMAT}UL/" "$O/src/inject_sb.c"
[ -z "$SB_LONG_PRESS" ] || sed_inplace -e "s/0x1c4f6ab44UL/${SB_LONG_PRESS}UL/" "$O/src/inject_sb.c"
[ -z "$SB_POSTER" ] || sed_inplace -e "s/0x1c507e0fcUL/${SB_POSTER}UL/" -e 's/"SBMainDisplayPolicyAggregator"/"SBPolicyAggregator"/' "$O/src/inject_sb.c"
[ -z "$SB_SWITCHER_OVERLAY" ] || sed_inplace -e "s/0x1c4af7860UL/${SB_SWITCHER_OVERLAY}UL/" "$O/src/inject_sb.c"
[ -z "$SB_RING_LEVEL" ] || sed_inplace -e "s/0x1c48c2cf4UL/${SB_RING_LEVEL}UL/" "$O/src/inject_sb.c"
[ -z "$SB_SIRI_PREWARM" ] || sed_inplace -e "s/0x1f0144c30UL/${SB_SIRI_PREWARM}UL/" "$O/src/inject_sb.c"
JOBS=${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.logicalcpu 2>/dev/null || echo 1)}
# Run independent compile/link and sign commands up to $JOBS in parallel, failing if any job fails.
JOB_PIDS=()
JOB_FAIL=0
run_job() {
	while [ "${#JOB_PIDS[@]}" -ge "$JOBS" ]; do
		local next_pids=()
		local waited=0
		for pid in "${JOB_PIDS[@]}"; do
			if kill -0 "$pid" 2>/dev/null; then
				next_pids+=("$pid")
			else
				wait "$pid" || JOB_FAIL=1
				waited=1
			fi
		done
		JOB_PIDS=("${next_pids[@]}")
		if [ "$waited" -eq 0 ] && [ "${#JOB_PIDS[@]}" -ge "$JOBS" ]; then
			sleep 0.1
		fi
	done
	"$@" &
	JOB_PIDS+=("$!")
}
wait_jobs() {
	for pid in "${JOB_PIDS[@]}"; do
		wait "$pid" || JOB_FAIL=1
	done
	JOB_PIDS=()
	[ "$JOB_FAIL" -eq 0 ] || { echo "inj26.sh: one or more parallel build jobs failed" >&2; exit 1; }
}

run_job $DYN -dynamiclib -install_name /hakios/lib/libhakios.dylib -framework CoreFoundation -framework IOKit -lobjc -o "$O/libhakios.dylib" "$O/src/inject.c"
# the status bar's clock past the hole punch: components/statusbar/inject_statusbar.c (16.5's statusbar.c checks 16.5's addresses)
# (what it knows of each board, user_boards.h, is made from the device packages that are there now)
"$RN/../tools/boards.py" gen --out "$O/boards" > /dev/null
run_job $DYN "${SB_DEFS[@]}" -DHAKIOS_POSTER_SWITCHER=1 -dynamiclib -install_name /hakios/lib/libhakios-sb.dylib -framework CoreFoundation -framework IOKit -lobjc -F"$SDK/System/Library/PrivateFrameworks" -weak_framework CMPhoto -o "$O/libhakios-sb.dylib" "$O/src/inject_sb.c" -I"$O/boards" "$RN/../components/statusbar/inject_statusbar.c" "$RN/../components/statusbar/sb_cellular.c" "$RN/userland/heic_vt.c"
# Cellular in Settings and Control Center (ported from melvincarroz/ios-hyper 4dbb3f7: components/cellular/cellular.m, non-ARC)
run_job $DYN -dynamiclib -install_name /hakios/lib/libhakios-cellular.dylib -framework Foundation -framework UIKit -lobjc \
	-Wl,-U,__CTServerConnectionGetCellularDataSettings -Wl,-U,__CTServerConnectionGetRadioModuleIsDead \
	-Wl,-U,__CTServerConnectionIsUserIdentityModuleRequired -Wl,-U,__NETRBClientGetGlobalServiceState -Wl,-U,__NETRBClientSetGlobalServiceState -Wl,-U,_MGCopyAnswer -Wl,-U,_MGCopyAnswerWithError -Wl,-U,__CTServerConnectionCopyFirmwareVersion -Wl,-U,_MGGetBoolAnswer -o "$O/libhakios-cellular.dylib" "$RN/../components/cellular/cellular.m"
# CallKit telephony provider over /dev/hakios-voice (ported from melvincarroz/ios-hyper 4dbb3f7: components/calls/inject_calls.m)
run_job $DYN -O2 -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-calls.dylib -framework Foundation -lobjc -o "$O/libhakios-calls.dylib" "$RN/../components/calls/inject_calls.m"
# Text messages (SMS over IMS/3GPP) via /dev/hakios-sms in imagent, BlastDoor, and MobileSMS (ported from melvincarroz/ios-hyper)
run_job $DYN -O2 -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-sms.dylib -framework Foundation -lobjc -o "$O/libhakios-sms.dylib" "$RN/../components/sms/inject_sms.m"
# Dynamic Island UI adjustments (ported from melvincarroz/ios-hyper: components/island/sb_island.m; opt-in via island=2556|2622|2796|2868)
run_job $DYN -O2 -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-island.dylib -framework Foundation -framework UIKit -framework QuartzCore -framework CoreGraphics -lobjc -o "$O/libhakios-island.dylib" "$RN/../components/island/sb_island.m"
# Software lock-screen passcode (ported from melvincarroz/ios-hyper, modeled on FakePass by alexia, MIT)
run_job $DYN -O2 -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-passcode.dylib -framework Foundation -lobjc -o "$O/libhakios-passcode.dylib" "$RN/../components/passcode/passcode.m"
# Face ID (ported from melvincarroz/ios-hyper 49d6b60): lock-screen face unlock in SpringBoard + Settings Face ID pane;
# its root daemon /hakios/bin/faceunlockd is built by root26-darwin.sh
run_job $DYN -O2 -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-faceid.dylib -framework Foundation -framework UIKit -framework QuartzCore -framework CoreGraphics -lobjc -o "$O/libhakios-faceid.dylib" "$RN/../components/faceid/faceid.m"
# Camera.app's preview given a size where AVFoundation leaves it none (components/camera/src/inject_camera_app.c)
run_job $DYN -dynamiclib -install_name /hakios/lib/libhakios-camapp.dylib -lobjc -o "$O/libhakios-camapp.dylib" "$RN/../components/camera/src/inject_camera_app.c"
# (libhakios-statusbar.dylib, in every application, also names an uncaught exception on the console: darwin/userland/uncaught.c,
# and has HEIC pictures decoded by VideoToolbox rather than its tile decoder, which fails here: darwin/userland/heic_vt.c --
# in SpringBoard too, through libhakios-sb.dylib)
# the App Store's SAP (Mescal) signature, made by sapd on the phone (tools/sapd), and the storefront it answers with
# (components/apple-id/src/inject_mescal.m and inject_store.c; root26-darwin.sh STOREFRONT=1 injects them into the store daemons)
run_job $DYN -dynamiclib -install_name /hakios/lib/libhakios-mescal.dylib -framework Foundation -lobjc -fobjc-arc -o "$O/libhakios-mescal.dylib" "$RN/../components/apple-id/src/inject_mescal.m"
# ... and the one keychain class Apple ID sign-in cannot store on a phone with no passcode
# (components/apple-id/src/inject_kc.c, 16.5's: it needs the prefix's MSHookFunction; root26-darwin.sh SIGNIN=1)
run_job $DYN -O2 -fblocks -dynamiclib -install_name /hakios/lib/libhakios-kc.dylib -framework CoreFoundation \
	-framework Security -lobjc -o "$O/libhakios-kc.dylib" "$RN/../components/apple-id/src/inject_kc.c"
run_job $DYN -fblocks -dynamiclib -install_name /hakios/lib/libhakios-store.dylib -framework CoreFoundation -lobjc -lc++abi -framework Foundation -o "$O/libhakios-store.dylib" "$RN/../components/apple-id/src/inject_store.c"
# hactivation: inside mobileactivationd, make MobileGestalt read as a development-fused part so the daemon
# short-circuits activation state to "Activated" (ported from 16.5; unblocked the App Store there). The
# never-set-up device is otherwise Unactivated, which a real browsing iPhone never is. (root26 INJECT_MORE)
run_job $DYN -fblocks -dynamiclib -install_name /hakios/lib/libhakios-mad.dylib -framework CoreFoundation -lobjc -Wl,-undefined,dynamic_lookup -o "$O/libhakios-mad.dylib" "$RN/../components/apple-id/src/inject_mad.c"
# fairplayd.H2 declines to serve FairPlay on this SEP-less device and exits at once, so an AMS thread
# blocks for ever on a FairPlay MIG RPC and the App Store bootstrap stalls behind it. Injected into
# fairplayd.H2 (root26 STOREFRONT), this takes com.apple.fairplayd over and answers every routine with
# a MIG error, so every AMS FairPlay call fails fast and the catalog proceeds
# (components/apple-id/first-generation/inject_fairplay.c).
run_job $DYN -fblocks -dynamiclib -install_name /hakios/lib/libhakios-fairplay.dylib -framework CoreFoundation -framework IOKit -lobjc -Wl,-undefined,dynamic_lookup -o "$O/libhakios-fairplay.dylib" "$RN/../components/apple-id/first-generation/inject_fairplay.c"
# Zero-Mac on-device Apple ID self-2FA, Anisette (apple-auth v0.1.7 + MbedTLS v3.6.2),
# FairPlay auto-enroll, and /dev/hakios_fp pager tools (opt-in via ZERO_MAC_FAIRPLAY=1)
ZMAC="$RN/../components/apple-id/zero-mac"
run_job $DYN -Os -fobjc-arc -fblocks -dynamiclib -I"$ZMAC" -install_name /hakios/lib/libhakios-store27.dylib -framework Foundation -framework CoreFoundation -framework Security -lobjc -o "$O/libhakios-store27.dylib" "$ZMAC/inject_store27.m"
run_job $DYN -Os -dynamiclib -install_name /hakios/lib/libhakios-fp27.dylib -lobjc -o "$O/libhakios-fp27.dylib" "$ZMAC/inject_fp27.c"
run_job $DYN -Os -I"$ZMAC" -o "$O/hakios-fpdec" "$ZMAC/hakios_fpdec.c"
ANI_DEPS=${ANI_DEPS:-$IOS/deps/anisette}
if [ ! -s "$ANI_DEPS/arm64e/libapple_auth_adi_arm64e.a" ] || \
   [ ! -s "$ANI_DEPS/arm64e/libmbedcrypto_arm64e.a" ] || \
   [ ! -f "$ANI_DEPS/arm64e/.apple_auth_v0_1_7_entropy_v3" ]; then
	ANI_DEPS="$ANI_DEPS" bash "$IOS_REPO/tools/build-anisette-deps.sh"
fi
run_job $DYN -std=c++20 -Os -fobjc-arc -I"$ZMAC" -I"$ANI_DEPS/apple-auth/include" -I"$ANI_DEPS/arm64e/aa_inc" -I"$ANI_DEPS/mbedtls/include" -framework Foundation -framework Security -lc++ -o "$O/hakios-anisetted" -x objective-c++ "$ZMAC/hakios_anisetted.mm" -x c++ "$ZMAC/redwood_fp_enroll.cpp" -x none "$ANI_DEPS/arm64e/libapple_auth_adi_arm64e.a" "$ANI_DEPS/arm64e/libmbedcrypto_arm64e.a"
# the layer tree of any application on the notification com.hakios.layers (rwtouch notify): inject_sb.c alone, which in a
# program that is not SpringBoard does only that (root26-darwin.sh LAYERS="NAME ...")
run_job $DYN -dynamiclib -install_name /hakios/lib/libhakios-layers.dylib -framework CoreFoundation -framework IOKit -lobjc -o "$O/libhakios-layers.dylib" "$O/src/inject_sb.c"
run_job $DYN -dynamiclib -install_name /hakios/lib/libhakios-statusbar.dylib -framework CoreFoundation -framework IOKit -lobjc -F"$SDK/System/Library/PrivateFrameworks" -weak_framework CMPhoto -o "$O/libhakios-statusbar.dylib" -I"$O/boards" "$RN/../components/statusbar/inject_statusbar.c" "$RN/userland/uncaught.c" "$RN/userland/heic_vt.c"
# the audio server's output device (AudioServerPlugIn, arm64e: the audio server is): the speaker route and its
# volume, Control Center's slider included; the samples go to /dev/hakios-audio when the kernel has it
run_job $DYN -DHAKIOS_IOS27 -bundle -framework CoreFoundation -o "$O/HakiosAudio" "$RN/../components/audio/audio_plugin.c"
run_job $DYN -dynamiclib -install_name /hakios/lib/libhakios-app.dylib -lobjc -o "$O/libhakios-app.dylib" "$O/src/inject_app.c"
# the tweak loader of the package manager's prefix (components/tweaks/inject_tweaks.c, as on 16.5): SpringBoard's library
# opens it when there is a /var/jb (inject_sb.c, load_tweaks), and etc/inject.conf names it for Settings
run_job $DYN -dynamiclib -install_name /hakios/lib/libhakios-tweaks.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-tweaks.dylib" "$RN/../components/tweaks/inject_tweaks.c"
# ... and a tweak to check that path with (components/tweaks/tweak_test.c: Settings, hooked through ElleKit)
run_job $DYN -dynamiclib -install_name /var/jb/usr/lib/TweakInject/hakios-tweaktest.dylib -lobjc -o "$O/hakios-tweaktest.dylib" "$RN/../components/tweaks/tweak_test.c"
run_job $DYN -dynamiclib -install_name /hakios/lib/libhakios-console.dylib -o "$O/libhakios-console.dylib" "$RN/userland/console_log.c"
run_job $DYN -dynamiclib -install_name /hakios/lib/libhakios-poster.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-poster.dylib" "$RN/../components/wallpaper/inject_poster.c"
run_job $DYN -dynamiclib -install_name /hakios/lib/libhakios-wallpaper.dylib -framework Foundation -framework QuartzCore -framework CoreGraphics -lobjc -o "$O/libhakios-wallpaper.dylib" "$RN/../components/wallpaper/inject_wallpaper.m"
# BlueTool: bluetoothd's "boot" and "init" answered by what the kernel did with the WCN6750's Bluetooth
# (darwin/userland/inject_bluetool.c)
run_job $DYN -dynamiclib -install_name /hakios/lib/libhakios-bluetool.dylib -o "$O/libhakios-bluetool.dylib" "$RN/userland/inject_bluetool.c"
# replayd: register software HEVC encoder (VCPHEVC.videocodec) and steer AVAssetWriterInput from H.264 to HEVC
# so Control Center screen recordings encode and save without AppleAVE2 (darwin/userland/inject_replayd.c)
run_job $DYN -fblocks -dynamiclib -install_name /hakios/lib/libhakios-replayd.dylib -framework CoreFoundation -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework IOSurface -framework IOKit -lobjc -o "$O/libhakios-replayd.dylib" "$RN/userland/inject_replayd.c"
run_job $DYN -dynamiclib -install_name /hakios/lib/libhakios-backlight.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-backlight.dylib" "$RN/../components/brightness/inject_backlight.c"
# the flashlight and the camera in cameracaptured, iOS 27's camera daemon: the kernel's /dev/hakios-torch and
# /dev/hakios-camera (components/camera/src/inject_capture.c; the capture device and its picture processor are 16.5's,
# components/camera/src/camera_device.c and camera_isp.c, with the iPhone 11's formats: HAKIOS_IOS27)
run_job $DYN -O2 -DHAKIOS_IOS27 -dynamiclib -install_name /hakios/lib/libhakios-capture.dylib -framework CoreFoundation \
	-framework CoreGraphics -framework CoreMedia -framework CoreVideo -framework IOSurface -lobjc -o "$O/libhakios-capture.dylib" \
	"$RN/../components/camera/src/inject_capture.c" "$RN/../components/camera/src/camera_device.c" "$RN/../components/camera/src/camera_isp.c"
# locationd's Mescal signer given up before it waits on fairplayd for good (components/location/inject_locationd.c)
run_job $DYN -dynamiclib -install_name /hakios/lib/liblocationd-silo.dylib -lobjc -o "$O/liblocationd-silo.dylib" "$RN/../components/location/inject_locationd.c"
# the brightness slider and Auto-Brightness to the kernel's hw.backlight (any device: components/brightness/inject_brightness.c)
run_job $DYN -dynamiclib -install_name /hakios/lib/libhakios-brightness.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-brightness.dylib" "$RN/../components/brightness/inject_brightness.c"
# Weather's saved state written in the order it is read (WeatherCore's AppConfiguration and five pieces of
# Weather's forecasts), so it reads back at launch with the city's sky (24B119 only: darwin/userland/inject_weather.c
# checks every word first and leaves another build alone)
run_job $DYN -dynamiclib -install_name /hakios/lib/libhakios-weather.dylib -o "$O/libhakios-weather.dylib" "$RN/userland/inject_weather.c"
# gpsd's GNSS device, in place of the iPhone 11's libolaf on the baseband's PCIe (components/location/gnss_device.cpp: C++,
# gnss::Device's 62-slot vtable; linked two-level to the two system libraries whose calls it interposes in gpsd)
run_job ${DYN/xnu-clang/xnu-clang++} -std=c++17 -fvisibility=hidden -dynamiclib -install_name /hakios/lib/libhakios-gnss.dylib \
	-o "$O/libhakios-gnss.dylib" "$RN/../components/location/gnss_device.cpp" "$RN/../components/location/tbd/libPCITransport.tbd" \
	"$RN/../components/location/tbd/libTelephonyUtilDynamic.tbd"
# locationd: a dead client's registration, CoreGPS's transport choice, a nil bundle path, fairplayd's lookup, the
# compass and the device's motion on the application processor, the phone's step counter
# (components/location/inject_locationd_gnss.c; linked two-level to CoreGPS for the one Swift function it replaces)
run_job $DYN -dynamiclib -install_name /hakios/lib/libhakios-locationd.dylib -framework CoreFoundation -o "$O/libhakios-locationd.dylib" \
	"$RN/../components/location/inject_locationd_gnss.c" "$RN/../components/location/tbd/CoreGPS.tbd"
# Paravirtual H.264 video encoder (Cisco openh264, ported from melvincarroz/ios-hyper components/video/src/vtparavirt.c):
# real-time H.264 encoding for cameracaptured (video recording + Live Photos) and replayd (screen recording).
# Build openh264 once with external/openh264/build.sh (produces $EXT/openh264/prefix/lib/libopenh264.a).
OHP=${OPENH264_PREFIX:-${EXT:-$XNUDEPS/external}/openh264/prefix}
if [ ! -f "$OHP/lib/libopenh264.a" ] && [ -x "$RN/../external/openh264/build.sh" ]; then
	"$RN/../external/openh264/build.sh"
fi
if [ -f "$OHP/lib/libopenh264.a" ]; then
	run_job $DYN -O2 -DHAKIOS_VTPV_ENC_ONLY -dynamiclib -install_name /hakios/lib/libhakios-videoenc.dylib -I"$OHP/include" \
		-framework CoreFoundation -framework IOSurface \
		-o "$O/libhakios-videoenc.dylib" "$RN/../components/video/src/vtparavirt.c" \
		"$OHP/lib/libopenh264.a" -lc++ -lm
else
	echo "inj26.sh: error: $OHP/lib/libopenh264.a not found (run external/openh264/build.sh for H.264 video recording)" >&2
	exit 1
fi
# IPA sideloading from SpringBoard's Home Screen "+" (adapted from melvincarroz/ios-hyper 0d349c3:
# components/installer/sb_installer.m, talking to /hakios/bin/installerd)
run_job $DYN -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-installer.dylib -framework Foundation -framework UIKit -framework QuartzCore -lz -lobjc -o "$O/libhakios-installer.dylib" "$RN/../components/installer/sb_installer.m"
# App Store Get/account UI hooks (adapted from melvincarroz/ios-hyper 0d349c3:
# components/store/hakios_get.m + hakios_account.m; requires ipatool + unfairplay + enrollment.snapshot for real downloads)
run_job $DYN -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-storeget.dylib -framework Foundation -framework UIKit -framework QuartzCore \
	-framework CoreGraphics -lobjc -o "$O/libhakios-storeget.dylib" "$RN/../components/store/hakios_get.m" "$RN/../components/store/hakios_account.m"
# libstdc++.6 compatibility shim (ported from melvincarroz/ios-hyper 0d349c3:
# components/compat/stdcxx/gnu_compat.cpp): re-exports libc++/libc++abi plus the 28 old GNU C++
# (GCC 4.2 ABI) symbols so apps linking /usr/lib/libstdc++.6.dylib (e.g., Instagram, PUBG Mobile) load.
run_job $DYN -x c++ -std=c++17 -dynamiclib -install_name /usr/lib/libstdc++.6.dylib -compatibility_version 7.0.0 \
	-current_version 104.1.0 -Wl,-reexport-lc++ -Wl,-reexport-lc++abi -o "$O/libstdc++.6.dylib" "$RN/../components/compat/stdcxx/gnu_compat.cpp"
# Plain arm64 (not arm64e) F_FULLFSYNC -> fsync() interposer for Go tools (ipatool/unfairplay) on HakiOS APFS
FULLFSYNC_TMP=$(mktemp -d)
if [ -x "${DARWIN_LD:-}" ]; then
	run_job xnu-clang -target arm64-apple-ios16.0 -isysroot "$SDK" --ld-path="$DARWIN_LD" -O2 -dynamiclib -install_name /hakios/lib/libhakios-fullfsync.dylib \
		-o "$FULLFSYNC_TMP/libhakios-fullfsync.dylib" "$RN/../components/store/fullfsync.c"
else
	run_job xnu-clang -arch arm64 -isysroot "$SDK" -O2 -Wl,-fixup_chains -dynamiclib -install_name /hakios/lib/libhakios-fullfsync.dylib \
		-o "$FULLFSYNC_TMP/libhakios-fullfsync.dylib" "$RN/../components/store/fullfsync.c"
fi
wait_jobs
sign_one() {
	local f=$1
	pac_strip "$f"
	"$LDID" -S "$f"
	echo "  $(basename "$f"): $(file -b "$f" | cut -c1-60)"
}
for f in "$O"/*.dylib "$O/HakiosAudio"; do
	[ "$(basename "$f")" = libhakios-fullfsync.dylib ] && continue
	run_job sign_one "$f"
done
wait_jobs
"$LDID" -S "$FULLFSYNC_TMP/libhakios-fullfsync.dylib"
mv "$FULLFSYNC_TMP/libhakios-fullfsync.dylib" "$O/"; rmdir "$FULLFSYNC_TMP"
echo "  libhakios-fullfsync.dylib: $(file -b "$O/libhakios-fullfsync.dylib" | cut -c1-60)"
