#!/bin/bash
# external/openh264/build.sh: Cisco's openh264 H.264 encoder as a static library, for libhakios-videoenc
# (components/video/src/vtparavirt.c: VideoToolbox's paravirtual H.264 encoder -- camera video, Live Photos, screen recording; darwin/userland/inj26.sh
# links it)
#   -> $EXT/openh264/prefix/{lib/libopenh264.a,include/wels/}
#
# Sources (fetched): https://github.com/cisco/openh264 v2.7.0 (1bca623, BSD-2-Clause), unchanged. Only the encoder, its
# picture processing and the common code, with their arm64 NEON assembly, compiled here file by file with the userland's
# compiler (darwin/userland/env.sh: arm64e code, iOS 16.5 SDK) -- its own Makefile wants Xcode's xcrun.
set -euo pipefail
# Prefer llvm-21 if present; fall back to XNU_CLANG_DIR / llvm-20 (used by CI build-dualboot.yml).
if [ -z "${LLVM:-}" ] && [ ! -x /usr/lib/llvm-21/bin/clang ]; then
	for cand in "${XNU_CLANG_DIR:-}" /usr/lib/llvm-20/bin; do
		if [ -n "$cand" ] && [ -x "$cand/clang" ] && [ -x "$cand/llvm-ar" ]; then
			LLVM="$cand"
			break
		fi
	done
fi
# shellcheck source=../lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
ext_need llvm sdk git
D=$EXT/openh264
ext_git https://github.com/cisco/openh264.git 1bca62311e447fd9c39fc93de2c4b96cd5ce971c "$D/src"
CCSTR="${DYN%% --ld-path*}"          # (the compiler and its flags, without the linker choice)
CCSTR="${CCSTR/-O1/}"
S=$D/src
rm -rf "$D/build" "$D/prefix"; mkdir -p "$D/build" "$D/prefix/lib" "$D/prefix/include/wels"
# the file lists of its own makefiles (codec/{common,processing,encoder}/targets.mk), the arm64 assembly with them
SRCS=()
for t in common processing encoder; do
	while IFS= read -r f; do SRCS+=("$f"); done < <(awk -v d="codec/$t/" '/_SRCDIR\)\/.*\.(cpp|S)\\$/ {
		sub(/^[ \t]*\$\([A-Z_]+\)\//, ""); sub(/\\$/, ""); print d $0 }' "$S/codec/$t/targets.mk" | grep -v -E '/(x86|arm|mips|loongarch)/')
done
[ "${#SRCS[@]}" -gt 60 ] || ext_die "openh264: only ${#SRCS[@]} source files found in its targets.mk"
INC="-I$S/codec/api/wels -I$S/codec/common/inc -I$S/codec/common/arm64 -I$S/codec/encoder/core/inc -I$S/codec/encoder/plus/inc
 -I$S/codec/processing/interface -I$S/codec/processing/src/common -I$S/codec/processing/src/adaptivequantization
 -I$S/codec/processing/src/downsample -I$S/codec/processing/src/scrolldetection -I$S/codec/processing/src/vaacalc"
DEFS="-DHAVE_NEON_AARCH64 -DAPPLE_IOS -DNDEBUG"
OBJS=()
for f in "${SRCS[@]}"; do
	o=$D/build/$(echo "${f%.*}" | tr / _).o
	case $f in
	*.S)   # shellcheck disable=SC2086
		$CCSTR -c $DEFS $INC -o "$o" "$S/$f" ;;
	*.cpp) # shellcheck disable=SC2086
		$CCSTR -c -x c++ -std=c++17 -stdlib=libc++ -O2 -fvisibility=hidden -fno-exceptions -Wno-everything $DEFS $INC -o "$o" "$S/$f" ;;
	esac || ext_die "openh264: $f did not compile"
	OBJS+=("$o")
done
"$LLVM/llvm-ar" rcs "$D/prefix/lib/libopenh264.a" "${OBJS[@]}"
cp "$S"/codec/api/wels/*.h "$D/prefix/include/wels/"
cp "$S/LICENSE" "$D/prefix/LICENSE.openh264"
echo "  openh264: $D/prefix (${#OBJS[@]} files, $(stat -c %s "$D/prefix/lib/libopenh264.a") bytes)"
