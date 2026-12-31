#!/bin/bash
# Unpack an iPhone IPSW you have on your own disk into the layout the image builders read:
#
#   DIR/rootfs/          the system volume (BuildManifest: OS)
#   DIR/cryptex/os/      the OS cryptex, with the dyld shared cache (Cryptex1,SystemOS)
#   DIR/cryptex/app/     the App cryptex (Cryptex1,AppOS)
#   DIR/dyld             a link to the shared cache's directory in cryptex/os
#   DIR/var.skel         the template of /private/var, with owners and modes (mkvarskel.py)
#   DIR/DeviceTree.bin   the iPhone's device tree, decoded: arch/arm64/boot/build.sh takes its identity from it
#   DIR/BuildManifest.plist
#
#   darwin/tools/unpack.sh IPSW [DIR]       DIR: the directory of the IPSW
#
# Nothing of Apple's is downloaded but what decrypts the IPSW's own images: an encrypted one (.aea, iOS 18
# and later) is opened with the key Apple's server gives for it, as `ipsw fw aea` asks. Each image is
# taken out of the IPSW, decrypted, unpacked and removed again, one at a time: the largest of iOS 27 is
# 9 GB as a disk image and 15 GB of files, and the disk never holds much more than that at once.
#
# Needs: unzip, 7z (7-Zip 23 or newer: it reads APFS), ipsw (github.com/blacktop/ipsw) for encrypted
# images and the device tree, cc. 7z leaves two things undone, which this finishes: files compressed
# with LZBITMAP (kernel/deps/build/lzbitmap/unzbm.c expands them) and symbolic links that lead out of
# their directory, which it writes as empty files.
set -euo pipefail
# (and inside $(...) as well: image's path is taken that way, and a failed unzip there went by unnoticed)
shopt -s inherit_errexit
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
[ $# -ge 1 ] && [ $# -le 2 ] || { sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 1; }
IPSW_ARG=$1
if [ -d "$IPSW_ARG" ]; then
	IPSW=$(cd "$IPSW_ARG" && pwd)
	IPSW_IS_DIR=1
else
	[ -f "$IPSW_ARG" ] || { echo "unpack.sh: $IPSW_ARG: no such file" >&2; exit 1; }
	IPSW=$(cd "$(dirname "$IPSW_ARG")" && pwd)/$(basename "$IPSW_ARG")
	IPSW_IS_DIR=0
fi
OUT=${2:-$(dirname "$IPSW")}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
for tool in unzip 7z ipsw cc python3; do
	command -v $tool > /dev/null || { echo "unpack.sh: $tool is not installed" >&2; exit 1; }
done
WORK=$OUT/unpack.tmp
mkdir -p "$WORK"
trap 'rm -rf "$WORK"' EXIT
UNZBM=$WORK/unzbm
cc -O2 -w -o "$UNZBM" "$REPO/kernel/deps/build/lzbitmap/unzbm.c" "$REPO/kernel/deps/build/lzbitmap/libzbitmap.c"

if [ "$IPSW_IS_DIR" = 1 ]; then
	cp "$IPSW/BuildManifest.plist" "$OUT/BuildManifest.plist"
else
	unzip -o -q "$IPSW" BuildManifest.plist -d "$OUT"
fi
# NAME PATH, for the images and the device tree of the IPSW's matching DEVICE_CLASS (or first build identity)
python3 - "$OUT/BuildManifest.plist" "${DEVICE_CLASS:-}" > "$WORK/parts" <<'PY'
import plistlib, sys
manifest = plistlib.load(open(sys.argv[1], 'rb'))
want_cls = (sys.argv[2] or '').lower()
bis = manifest['BuildIdentities']
picked = None
if want_cls:
    for bi in bis:
        info = bi.get('Info', {})
        if str(info.get('DeviceClass', '')).lower() == want_cls and 'Customer Erase Install' in str(info.get('Variant', '')):
            picked = bi
            break
    if picked is None:
        for bi in bis:
            if str(bi.get('Info', {}).get('DeviceClass', '')).lower() == want_cls:
                picked = bi
                break
    if picked is None:
        sys.exit(f'unpack.sh: DeviceClass {want_cls} not found in BuildManifest.plist')
else:
    picked = bis[0]
info = picked.get('Info', {})
print('version', manifest['ProductVersion'], manifest['ProductBuildVersion'], info.get('DeviceClass', ''))
identity = picked['Manifest']
for key, name in (('OS', 'rootfs'), ('Cryptex1,SystemOS', 'cryptex/os'), ('Cryptex1,AppOS', 'cryptex/app'),
                  ('DeviceTree', 'devicetree')):
    if key in identity:
        print(name, identity[key]['Info']['Path'])
PY
read -r _ version build devcls < <(grep '^version ' "$WORK/parts")
echo "unpack.sh: iOS $version ($build, ${devcls:-default}) into $OUT"

# 7z writes a link that leads out of its directory as an empty file and says so in its log ("Dangerous link
# ... was ignored : PATH : TARGET"): those are made what they are.
links() { # links DIR LOG
	python3 - "$1" "$2" <<'PY'
import os, sys
root, made = sys.argv[1], 0
for line in open(sys.argv[2], errors='replace'):
    if 'link' not in line or 'was ignored : ' not in line:
        continue
    path, target = line.split('was ignored : ', 1)[1].rstrip('\n').split(' : ', 1)
    place = os.path.join(root, path)
    if os.path.lexists(place):
        if os.path.islink(place) or not os.path.isfile(place) or os.path.getsize(place) != 0:
            sys.exit(f'unpack.sh: {place} is not the empty file 7z leaves for a link')
        os.unlink(place)
    os.makedirs(os.path.dirname(place), exist_ok=True)
    os.symlink(target, place)
    made += 1
if made:
    print(f'unpack.sh: {made} links made in {root}')
PY
}

image() { # image PATH-IN-IPSW: the disk image out of the IPSW, decrypted, in WORK; its path on stdout
	local image
	image=$WORK/$(basename "$1")
	if [ "$IPSW_IS_DIR" = 1 ]; then
		mv "$IPSW/$(basename "$1")" "$image" || return 1
	else
		unzip -o -q -j "$IPSW" "$1" -d "$WORK" || return 1
	fi
	if [ "${image%.aea}" != "$image" ]; then
		(cd "$WORK" && ipsw fw aea "$image" -o "$WORK" > /dev/null 2>&1) || { echo "unpack.sh: ipsw could not decrypt $1" >&2; return 1; }
		rm "$image"
		image=${image%.aea}
	fi
	[ -s "$image" ] || { echo "unpack.sh: $1: no image came out of the IPSW" >&2; return 1; }
	echo "$image"
}

# The template of /private/var with its owners and modes, which extraction on Linux does not keep: from the
# system volume's listing (mkvarskel.py). init makes the directories from it at every boot.
# A listing without /private/var (7z could not read the image) would still give the few directories mkvarskel.py
# adds by itself, and root26-darwin.sh takes any var.skel that is not empty: that stops here instead, and the
# file is put in its place only when whole.
var_skel() { # var_skel IMAGE
	local -a tflag=()
	if [ "$(dd if="$1" bs=1 skip=32 count=4 2>/dev/null)" = "NXSB" ]; then
		tflag=(-tAPFS)
	fi
	7z l -slt "${tflag[@]}" "$1" > "$WORK/listing" 2> /dev/null || true
	if ! grep -q '^Path = private/var/' "$WORK/listing"; then
		echo "unpack.sh: 7z lists nothing of /private/var in $1: no var.skel" >&2
		return 1
	fi
	python3 "$HERE/mkvarskel.py" "$WORK/listing" > "$OUT/var.skel.tmp"
	mv "$OUT/var.skel.tmp" "$OUT/var.skel"
	rm "$WORK/listing"
	echo "unpack.sh: var.skel: $(grep -c . "$OUT/var.skel") entries"
}

unpack() { # unpack NAME PATH-IN-IPSW
	local dir=$OUT/$1 image
	if [ -f "$dir/.done" ]; then
		echo "unpack.sh: $1: there already ($dir/.done)"
		if [ "$1" = rootfs ] && [ ! -s "$OUT/var.skel" ]; then
			image=$(image "$2")
			var_skel "$image"
			rm "$image"
		fi
		return
	fi
	rm -rf "$dir"
	echo "unpack.sh: $1: $2"
	image=$(image "$2")
	local -a tflag=()
	if [ "$(dd if="$image" bs=1 skip=32 count=4 2>/dev/null)" = "NXSB" ]; then
		tflag=(-tAPFS)
	fi
	7z x -y -snl "${tflag[@]}" "$image" -o"$dir" > "$WORK/7z.log" 2>&1 || true
	[ "$1" = rootfs ] && var_skel "$image"
	rm "$image"
	if ! grep -q '^Everything is Ok' "$WORK/7z.log"; then
		# what 7z calls errors here are the links above and the LZBITMAP files ("Unsupported Method", finished
		# below); anything else stops the unpacking
		if grep -Ei '^ERROR|No space left|Disk full|Write error|Can not open output file' "$WORK/7z.log" | grep -v -e 'link .*was ignored' -e 'Unsupported Method' | grep -q .; then
			grep -Ei '^ERROR|No space left|Disk full|Write error|Can not open output file' "$WORK/7z.log" | grep -v -e 'link .*was ignored' -e 'Unsupported Method' | head -n 20 >&2
			echo "unpack.sh: $1: 7z failed (its log: $WORK/7z.log)" >&2
			trap - EXIT
			exit 1
		fi
	fi
	JOBS=${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.logicalcpu 2>/dev/null || echo 1)}
	find "$dir" -type f -name '*:com.apple.decmpfs' -print0 | sed -z 's/:com\.apple\.decmpfs$//' |
		xargs -0 -r -P "$JOBS" -n 200 "$UNZBM"
	local left
	left=$(find "$dir" -name '*:com.apple.*' | wc -l)
	[ "$left" -eq 0 ] || { echo "unpack.sh: $1: $left files are still compressed" >&2; exit 1; }
	links "$dir" "$WORK/7z.log"
	touch "$dir/.done"
	echo "unpack.sh: $1: $(du -sh "$dir" | cut -f1)"
}

while read -r name path; do
	case "$name" in
	rootfs) unpack "$name" "$path" ;;
	cryptex/os | cryptex/app)
		if [ "${SKIP_CRYPTEX:-0}" = "1" ]; then
			echo "unpack.sh: skipping $name ($path) (SKIP_CRYPTEX=1)"
		else
			unpack "$name" "$path"
		fi
		;;
	devicetree)
		if [ "$IPSW_IS_DIR" = 1 ]; then
			mv "$IPSW/$(basename "$path")" "$WORK/$(basename "$path")"
		else
			unzip -o -q -j "$IPSW" "$path" -d "$WORK"
		fi
		ipsw img4 im4p extract "$WORK/$(basename "$path")" -o "$OUT/DeviceTree.bin" > /dev/null 2>&1
		echo "unpack.sh: the device tree: $(basename "$path")" ;;
	esac
done < "$WORK/parts"
ln -sfn cryptex/os/System/Library/Caches/com.apple.dyld "$OUT/dyld"
echo "unpack.sh: done: iOS $version ($build) in $OUT"
