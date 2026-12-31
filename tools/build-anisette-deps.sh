#!/bin/bash
# Build clean-room arm64e static libraries for /hakios/bin/hakios-anisetted:
#   - apple-auth v0.1.7 (MIT; includes per-DSID Store V1 MD + Profile::synchronize midSyncMachine)
#   - MbedTLS v3.6.2 (Apache-2.0 / GPL-2.0-or-later) libmbedcrypto
#
# Output directory: $ANI_DEPS/arm64e/{libapple_auth_adi_arm64e.a,libmbedcrypto_arm64e.a}
# Idempotent: exits 0 immediately if both static archives already exist.
set -euo pipefail

IOS_REPO=$(cd "$(dirname "$0")/.." && pwd)
# shellcheck source=../darwin/userland/env.sh
source "$IOS_REPO/darwin/userland/env.sh"

ANI_DEPS=${ANI_DEPS:-$IOS/deps/anisette}
OUT=$ANI_DEPS/arm64e
AA_VER=v0.1.7
# Bump stamp whenever libmbedcrypto flags or apple-auth version change
# (v3: apple-auth v0.1.7 upstream Store V1 + Profile::synchronize + platform /dev/urandom entropy).
ENTROPY_STAMP=$OUT/.apple_auth_v0_1_7_entropy_v3

if [ -s "$OUT/libapple_auth_adi_arm64e.a" ] && [ -s "$OUT/libmbedcrypto_arm64e.a" ] && \
   [ -f "$ENTROPY_STAMP" ] && \
   [ -d "$ANI_DEPS/apple-auth/include" ] && [ -d "$ANI_DEPS/mbedtls/include" ] && \
   [ -s "$OUT/aa_inc/apple_auth/export.h" ]; then
	echo "build-anisette-deps: cached archives present in $OUT"
	exit 0
fi

mkdir -p "$ANI_DEPS" "$OUT/obj_mbed" "$OUT/obj_aa" "$OUT/aa_inc/apple_auth"

if [ ! -d "$ANI_DEPS/mbedtls/.git" ]; then
	echo "build-anisette-deps: cloning MbedTLS v3.6.2..."
	git clone --depth 1 --branch v3.6.2 https://github.com/Mbed-TLS/mbedtls.git "$ANI_DEPS/mbedtls"
fi

if [ ! -d "$ANI_DEPS/apple-auth/.git" ]; then
	echo "build-anisette-deps: cloning apple-auth $AA_VER..."
	git clone --depth 1 --branch "$AA_VER" https://github.com/apple-auth/apple-auth.git "$ANI_DEPS/apple-auth"
else
	CUR_TAG=$(git -C "$ANI_DEPS/apple-auth" describe --tags --exact-match 2>/dev/null || echo "")
	if [ "$CUR_TAG" != "$AA_VER" ]; then
		echo "build-anisette-deps: updating cached apple-auth ($CUR_TAG -> $AA_VER)..."
		git -C "$ANI_DEPS/apple-auth" checkout -- . >/dev/null 2>&1 || true
		git -C "$ANI_DEPS/apple-auth" fetch --depth 1 origin tag "$AA_VER"
		git -C "$ANI_DEPS/apple-auth" checkout -f "$AA_VER"
		rm -rf "$OUT/obj_aa" "$OUT/libapple_auth_adi_arm64e.a" "$ENTROPY_STAMP"
		mkdir -p "$OUT/obj_aa"
	fi
fi

# Note: apple-auth v0.1.7 integrates per-DSID Store V1 MD provisioning (22d0654) and
# Profile::synchronize (a707587) upstream; apple-auth-store-v1-md.patch is no longer needed.

if [ "$DARWIN_LLD" = 0 ]; then
	ARCH_FLAGS=(-arch arm64e -isysroot "$SDK" -miphoneos-version-min=16.0 -Os)
else
	ARCH_FLAGS=(-arch arm64 -Xclang -target-feature -Xclang +pauth -isysroot "$SDK" -miphoneos-version-min=16.0 -Os)
fi

AR_BIN=${AR_BIN:-$(command -v llvm-ar || command -v ar)}
JOBS=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)

# 1. Cross-compile MbedTLS v3.6.2 libmbedcrypto (with platform /dev/urandom entropy enabled)
if [ ! -s "$OUT/libmbedcrypto_arm64e.a" ] || [ ! -f "$ENTROPY_STAMP" ]; then
	echo "build-anisette-deps: compiling libmbedcrypto_arm64e.a ($JOBS jobs)..."
	rm -rf "$OUT/obj_mbed" "$OUT/libmbedcrypto_arm64e.a" "$ENTROPY_STAMP"
	mkdir -p "$OUT/obj_mbed"
	MBED_SRCS=()
	for f in "$ANI_DEPS/mbedtls/library/"*.c; do
		b=$(basename "$f")
		case "$b" in
		ssl_*|x509*|net_sockets.c|debug.c|mps_*.c|pkcs7.c) continue ;;
		esac
		MBED_SRCS+=("$f")
	done
	printf '%s\0' "${MBED_SRCS[@]}" | xargs -0 -P "$JOBS" -I{} bash -c '
		src="$1"; out="$2"; shift 2
		obj="$out/$(basename "${src%.c}.o")"
		xnu-clang "$@" -c "$src" -o "$obj"
	' _ {} "$OUT/obj_mbed" "${ARCH_FLAGS[@]}" \
		-I"$ANI_DEPS/mbedtls/include" -I"$ANI_DEPS/mbedtls/library" \
		-Wno-unused-command-line-argument
	"$AR_BIN" rcs "$OUT/libmbedcrypto_arm64e.a" "$OUT/obj_mbed/"*.o
	NM_BIN=$(command -v llvm-nm || command -v nm || true)
	if [ -n "$NM_BIN" ]; then
		if ! NM_OUT=$("$NM_BIN" -g --defined-only "$OUT/libmbedcrypto_arm64e.a"); then
			echo "build-anisette-deps: ERROR: $NM_BIN failed on libmbedcrypto_arm64e.a" >&2
			exit 1
		fi
		if ! ENTROPY_SYM=$(grep -m1 "mbedtls_platform_entropy_poll" <<<"$NM_OUT"); then
			echo "build-anisette-deps: ERROR: mbedtls_platform_entropy_poll missing from libmbedcrypto_arm64e.a" >&2
			exit 1
		fi
		echo "build-anisette-deps: verified symbol: $ENTROPY_SYM"
	fi
	touch "$ENTROPY_STAMP"
fi

# 2. Cross-compile apple-auth v0.1.7 core static library (libapple_auth_adi_arm64e.a)
# Generate static export header matching CMake GenerateExportHeader(apple_auth BASE_NAME APPLE_AUTH)
cat > "$OUT/aa_inc/apple_auth/export.h" <<'EOF'
#ifndef APPLE_AUTH_EXPORT_H
#define APPLE_AUTH_EXPORT_H

#ifndef APPLE_AUTH_STATIC_DEFINE
#define APPLE_AUTH_STATIC_DEFINE
#endif

#define APPLE_AUTH_EXPORT
#define APPLE_AUTH_NO_EXPORT
#define APPLE_AUTH_DEPRECATED
#define APPLE_AUTH_DEPRECATED_EXPORT APPLE_AUTH_EXPORT
#define APPLE_AUTH_DEPRECATED_NO_EXPORT APPLE_AUTH_NO_EXPORT

#endif
EOF

if [ ! -s "$OUT/libapple_auth_adi_arm64e.a" ]; then
	echo "build-anisette-deps: compiling libapple_auth_adi_arm64e.a ($JOBS jobs)..."
	# Exact apple_auth::core source list from apple-auth v0.1.7 CMakeLists.txt
	AA_SRCS=(
		"$ANI_DEPS/apple-auth/src/adi/core.cpp"
		"$ANI_DEPS/apple-auth/src/adi/key_derivation.cpp"
		"$ANI_DEPS/apple-auth/src/adi/file_key/mutation.cpp"
		"$ANI_DEPS/apple-auth/src/adi/state.cpp"
		"$ANI_DEPS/apple-auth/src/adi/otp.cpp"
		"$ANI_DEPS/apple-auth/src/adi/mac.cpp"
		"$ANI_DEPS/apple-auth/src/adi/android.cpp"
		"$ANI_DEPS/apple-auth/src/adi/ios.cpp"
		"$ANI_DEPS/apple-auth/src/adi/parameters.cpp"
		"$ANI_DEPS/apple-auth/src/adi/provisioning.cpp"
		"$ANI_DEPS/apple-auth/src/adi/provisioning/mixer.cpp"
		"$ANI_DEPS/apple-auth/src/adi/provisioning/seed.cpp"
		"$ANI_DEPS/apple-auth/src/api/c_api.cpp"
		"$ANI_DEPS/apple-auth/src/crypto/crypto.cpp"
		"$ANI_DEPS/apple-auth/src/crypto/session_crypto.cpp"
		"$ANI_DEPS/apple-auth/src/crypto/srp.cpp"
		"$ANI_DEPS/apple-auth/src/sap/session.cpp"
		"$ANI_DEPS/apple-auth/src/sap/certificate.cpp"
		"$ANI_DEPS/apple-auth/src/store/core.cpp"
	)
	printf '%s\0' "${AA_SRCS[@]}" | xargs -0 -P "$JOBS" -I{} bash -c '
		src="$1"; out="$2"; shift 2
		rel="${src#*/src/}"
		obj="$out/$(echo "${rel%.cpp}" | tr "/" "_").o"
		xnu-clang++ "$@" -c "$src" -o "$obj"
	' _ {} "$OUT/obj_aa" "${ARCH_FLAGS[@]}" -std=c++20 \
		-I"$ANI_DEPS/apple-auth/include" -I"$ANI_DEPS/apple-auth/src" \
		-I"$OUT/aa_inc" -I"$ANI_DEPS/mbedtls/include" \
		-DAPPLE_AUTH_STATIC_DEFINE -DAPPLE_AUTH_USE_MBEDTLS=1 \
		-Wno-unused-command-line-argument
	rm -f "$OUT/libapple_auth_adi_arm64e.a"
	"$AR_BIN" rcs "$OUT/libapple_auth_adi_arm64e.a" "$OUT/obj_aa/"*.o
fi

echo "build-anisette-deps: ready in $OUT"
ls -lh "$OUT/libmbedcrypto_arm64e.a" "$OUT/libapple_auth_adi_arm64e.a"
