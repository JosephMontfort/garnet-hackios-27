#!/bin/bash
# Give the build ath11k's descriptions of the messages a WCN6750's firmware speaks, for
# drivers/board/wlfw.c (the stand-in for ath11k's own qmi.c: see the top of that file). They are
# taken out of the driver's sources as they are -- the structures of its qmi.h and the message
# tables of its qmi.c, plus the two tables of the configuration message from hw.c and the
# definitions they are written in (ce.h, htc.h) -- and written as one header beside wlfw.c, where
# the compiler finds it and git does not: ath11k's text is BSD-3-Clause-Clear and is not kept in
# the repository. Without that header wlfw.c compiles to a line that says so, and the firmware is
# never told to go into mission mode (no Wi-Fi).
#
# The sources are the ones kernel/lx/build.sh (the driver's build) has already unpacked when that
# ran; this script only fetches the same release itself when they are not there.
#
# usage: tools/mk-wlfw.sh [OUTDIR]        (kernel/build.sh runs it after the driver's build)
set -e
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
# the build's own variables when this is run from kernel/build.sh, env.sh's otherwise
if [ -z "${XNU_SRC:-}" ] || [ -z "${XNUDEPS:-}" ]; then
	# shellcheck source=../kernel/env.sh
	source "$ROOT/kernel/env.sh"
fi
OUT=${1:-$XNU_SRC/bsd/dev/board}
VERSION=7.0.14
SHA256=de9999b784d2293f00d39c62d8f92a08ab8a54bc4e80ffd250a0c09cb07a0f98
ATH=drivers/net/wireless/ath
SHARED=$XNUDEPS/build/ath11k/src/ath11k
B=$XNUDEPS/build/ath11k-linux

[ -d "$OUT" ] || { echo "mk-wlfw.sh: no $OUT: assemble the kernel's tree first (kernel/build.sh does)" >&2; exit 1; }

if [ -f "$SHARED/qmi.c" ] && [ -f "$SHARED/qmi.h" ] && [ -f "$SHARED/core.c" ] && [ -f "$SHARED/hw.c" ]; then
	echo "mk-wlfw.sh: the driver's sources: $SHARED (kernel/lx/build.sh's)"
	SRC=$SHARED
else
	echo "mk-wlfw.sh: the driver's sources are not there: fetching Linux $VERSION"
	mkdir -p "$B"
	cd "$B"
	if [ "$(cat .release 2>/dev/null)" != "$VERSION $SHA256" ]; then
		[ -f linux-$VERSION.tar.xz ] || curl -sL --fail -o linux-$VERSION.tar.xz \
			"https://cdn.kernel.org/pub/linux/kernel/v${VERSION%%.*}.x/linux-$VERSION.tar.xz"
		echo "$SHA256  linux-$VERSION.tar.xz" | sha256sum -c --quiet
		rm -rf unpacked ath11k
		mkdir unpacked
		tar xJf linux-$VERSION.tar.xz -C unpacked --strip-components=1 \
			linux-$VERSION/$ATH/ath11k $ATH/spectral_common.h
		# every file must say itself that it may be used so: the licence is checked, not assumed
		for f in unpacked/$ATH/ath11k/*.[ch] unpacked/$ATH/spectral_common.h; do
			case "$(head -6 "$f")" in
			*"SPDX-License-Identifier: BSD-3-Clause-Clear"*) ;;
			*"Permission to use, copy, modify, and/or distribute this software"*) ;;	# (ISC, spelt out)
			*) echo "mk-wlfw.sh: $f does not carry the licence expected" >&2; exit 1 ;;
			esac
		done
		mv unpacked/$ATH/ath11k ath11k
		rm -rf unpacked
		echo "$VERSION $SHA256" > .release
	fi
	SRC=$B/ath11k
fi

python3 - "$SRC" "$VERSION" > "$OUT/wlfw_ath11k.h.new" <<'PY'
import re
import sys

src, release = sys.argv[1], sys.argv[2]


def read(name):
    """One of the driver's files; a file this release does not have is said, not guessed."""
    try:
        return open(src + '/' + name).read()
    except OSError:
        print('#error ath11k\'s %s is not in %s: this header is not whole' % (name, src))
        sys.stdout.flush()
        sys.exit(1)


def find(pattern, text, what, flags=re.S):
    match = re.search(pattern, text, flags)
    if match is None:
        print('/* mk-wlfw.sh: %s is not in this release of the driver: the exchange cannot be built */' % what)
        sys.stdout.flush()
        sys.exit(2)
    return match.group(0)


c = read('qmi.c')
h = read('qmi.h')
print('/* ath11k\'s qmi.h and the message tables of its qmi.c (Linux %s, BSD-3-Clause-Clear), put together by' % release)
print(' * tools/mk-wlfw.sh: not to be edited, not to be kept. */')
# the names qmi.h uses of a Linux kernel around it, outside its message definitions: nothing here does anything
print('''#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint16_t __le16;
typedef uint32_t __le32;
typedef uint64_t __le64;
typedef uint64_t dma_addr_t;
#define __iomem
struct list_head { struct list_head *next, *prev; };
struct work_struct { int unused; };
struct workqueue_struct;
typedef struct { int unused; } spinlock_t;
typedef struct { int unused; } wait_queue_head_t;
''')
print(re.sub(r'^#include <linux/[^>]*>\n', '', h, flags=re.M))
# every table, in the file's order (a table is used by the ones after it)
tables = re.findall(r'static const struct qmi_elem_info \w+\[\] = \{.*?\n\};\n', c, re.S)
if not tables:
    print('/* mk-wlfw.sh: no message table of qmi.c was found */')
    sys.stdout.flush()
    sys.exit(2)
print('\n'.join(tables))

# What the configuration message is made of for this chip: the two tables its entry of the
# driver's parameter list (core.c) names, from hw.c, with the definitions they are written in
# (ce.h, htc.h), and from that entry how many of each table's rows are sent.
core = read('core.c')
hw = read('hw.c')
ce = read('ce.h')
htc = read('htc.h')
entry = find(r'"wcn6750 hw1\.0".*?\n\t\},', core, 'the WCN6750\'s entry of core.c')


def of(field):
    match = re.search(r'\.%s = (\w+),' % field, entry)
    if match is None:
        print('/* mk-wlfw.sh: %s is not in the WCN6750\'s entry of core.c */' % field)
        sys.stdout.flush()
        sys.exit(2)
    return match.group(1)


print('/* as Linux has it on a little-endian machine, whatever this kernel\'s headers define */')
print('#undef __BIG_ENDIAN\n#define __cpu_to_le32(x) (x)')
print(find(r'#define CE_ATTR_BYTE_SWAP_DATA.*?#endif\n', ce, 'CE_ATTR_BYTE_SWAP_DATA of ce.h'))
print(''.join(re.findall(r'^#define PIPEDIR_\w+.*\n', ce, re.M)))
for name in ('service_to_pipe', 'ce_pipe_config'):
    print(find(r'struct %s \{.*?\n\};\n' % name, ce, 'struct %s of ce.h' % name))
print(find(r'enum ath11k_htc_svc_gid \{.*?\n\};\n', htc, 'ath11k_htc_svc_gid of htc.h'))
print(find(r'#define SVC\(group, idx\).*?\n.*?\n', htc, 'the SVC macro of htc.h'))
print(find(r'enum ath11k_htc_svc_id \{.*?\n\};\n', htc, 'ath11k_htc_svc_id of htc.h'))
print('#undef SVC')
for kind, field in (('ce_pipe_config', 'target_ce_config'), ('service_to_pipe', 'svc_to_ce_map')):
    print('static ' + find(r'const struct %s %s\[\] = \{.*?\n\};\n' % (kind, of(field)), hw,
                          '%s of hw.c' % field))
print('#define WLFW_PIPES\t\t%s\n#define WLFW_PIPE_COUNT\t\t%s' % (of('target_ce_config'), of('target_ce_count')))
print('#define WLFW_SERVICES\t\t%s\n#define WLFW_SERVICE_COUNT\t%s' % (of('svc_to_ce_map'), of('svc_to_ce_map_len')))
print('#define WLFW_SENDS_INI\t\t%d\t/* fw_wmi_diag_event */' % (of('fw_wmi_diag_event') == 'true'))
print('#define WLFW_SHADOW_REGISTERS\t%d\t/* supports_shadow_regs */' % (of('supports_shadow_regs') == 'true'))
PY

if cmp -s "$OUT/wlfw_ath11k.h.new" "$OUT/wlfw_ath11k.h" 2>/dev/null; then
	rm "$OUT/wlfw_ath11k.h.new"
else
	mv "$OUT/wlfw_ath11k.h.new" "$OUT/wlfw_ath11k.h"
fi
echo "mk-wlfw.sh: $OUT/wlfw_ath11k.h ($(grep -c 'qmi_elem_info .*\[\] = {' "$OUT/wlfw_ath11k.h") tables)"
