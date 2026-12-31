#!/bin/bash
# external/faceid/build.sh: the four face models Face ID needs that the iOS 27 IPSW (iPhone12,1) leaves out
#   -> $EXT/faceid/Vision.framework/ (darwin/tools/mkimage26.py FACEID_V165 puts them in the system image's
#      Vision.framework under the names iOS 27's networks ask for)
#
# The iPhone 11's iOS 27 carries these networks' weights for the Neural Engine only; Face ID here runs them on the CPU,
# with the CPU weights of iOS 16.5 (the same networks: iOS 27's differ from 16.5's only in an "mldb_token"): the
# faceprint facerec_fp3.1.3b_fa1.3, facerec_fa1.3_lightweight, landmarksflow, faceSemantics -- 18 MB.
# Taken from Apple's iOS 16.5 for the iPhone X (20F66): only its root file system image (4.7 GB, one member of the IPSW,
# fetch-from-ipsw.py reads it straight from Apple's servers and resumes a broken download) and from that only these four
# files, each checked against its SHA-256. The image is deleted afterwards (KEEP=1 keeps it).
# IPSW16=FILE: an iPhone10,3/10,6 16.5 IPSW already on disk instead of the download.
# Apple's files: never part of this repository.
set -euo pipefail
# shellcheck source=../lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
HERE=$EXT_DIR/faceid
ext_need 7z python3
D=$EXT/faceid
V=System/Library/Frameworks/Vision.framework
MEMBER=096-04088-077.dmg                  # iOS 16.5 (20F66) iPhone10,3/10,6: the root file system, APFS
mkdir -p "$D/Vision.framework"
check() {
	sha256sum -c --quiet - <<EOF
46d73c78cc8230c132fbcc95daae7161762a6e5809242049fd5d5a80fe3d42c8  $D/Vision.framework/facerec_fp3.1.3b_fa1.3.espresso.weights_nonane
fd25ad356b7d03b8613e9d8ac4b851b7d3b604ff5f8ae68bc8cce3e8d9937d4b  $D/Vision.framework/facerec_fa1.3_lightweight_fp16.espresso.weights_nonane
f52f4292b1e8ef16a10fe9a99920baa84fe3ec0ba0f351dd52f386d5461aa401  $D/Vision.framework/landmarksflow-gwkf986dmy_63053_plus_8dtz95rnyx_quantized.espresso.weights
07274f2906d9d0ec0f61180b1f596407f630a5eb5f48961b87d757ed71809645  $D/Vision.framework/faceSemantics_v1_15class_quant.espresso.weights_nonane
EOF
}
if check > /dev/null 2>&1; then echo "  Face ID models: already in $D/Vision.framework"; exit 0; fi
if [ ! -f "$D/rootfs16.dmg" ]; then
	if [ -n "${IPSW16:-}" ]; then
		ext_need unzip
		unzip -p "$IPSW16" "$MEMBER" > "$D/rootfs16.dmg.part" || ext_die "$IPSW16 has no $MEMBER (not iOS 16.5 20F66 for iPhone10,3/10,6?)"
	else
		echo "  Face ID models: downloading iOS 16.5's root file system from Apple (4.7 GB, once)"
		python3 "$HERE/fetch-from-ipsw.py" "$MEMBER" "$D/rootfs16.dmg.part" || ext_die "the download from Apple failed: run again to resume"
	fi
	mv "$D/rootfs16.dmg.part" "$D/rootfs16.dmg"
fi
rm -rf "$D/x"
7z x -y -o"$D/x" "$D/rootfs16.dmg" "$V/facerec_fp3.1.3b_fa1.3.espresso.weights_nonane" \
	"$V/facerec_fa1.3_lightweight_fp16.espresso.weights_nonane" \
	"$V/landmarksflow-gwkf986dmy_63053_plus_8dtz95rnyx_quantized.espresso.weights" \
	"$V/faceSemantics_v1_15class_quant.espresso.weights_nonane" > "$D/7z.log" 2>&1 || ext_die "7z could not read $D/rootfs16.dmg ($D/7z.log)"
mv "$D/x/$V"/* "$D/Vision.framework/"
rm -rf "$D/x"
chmod 644 "$D/Vision.framework"/*
check || ext_die "the face models are not the expected files (rm -rf $D and run again)"
[ "${KEEP:-0}" = 1 ] || rm -f "$D/rootfs16.dmg"
echo "  Face ID models: $D/Vision.framework (4 files, $(du -sh "$D/Vision.framework" | cut -f1))"
