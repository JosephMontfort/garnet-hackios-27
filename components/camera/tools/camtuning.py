#!/usr/bin/env python3
"""Make a camera's colour tuning, as libhakios-media's processor reads it (components/camera/src/camera_isp.c,
isp_load_tuning), out of the camera's tuning file of Android's camera stack
(/vendor/lib64/camera/com.qti.tuned.<name>.bin of the phone: the vendor's, kept in fw-camera/ and never in
the repository; so is what this makes of it).

usage: camtuning.py TUNED.bin OUT.isp     (camtuning.py TUNED.bin -   lists what is there only)

The tuning file is a "QTI Chromatix Header" file — either "Parameter Parser V3.0.1" (0x38-byte symbols,
mod_<name>_led_idx_data) or "Parameter Parser V3.5.1" (0x3c-byte symbols, mod_<name>_trigger_data guided by
control_var_type), laid out as the sensors' module files are (see camsensor.py): a table of symbols and the
data they point into. Two of its modules are taken, each as Chromatix keeps it -- a tree whose flash axis
(led_idx_data / control_var_type 100: 0 without one, the only one taken) leads to the scene's light (lux index,
control_var_type 0: Qualcomm's measure of how dark the scene is, higher is darker), and then the light's colour
temperature (CCT in kelvin, control_var_type 6):

  cc13 (the colour matrix, IPE's): per light and temperature a 3x3 matrix from the sensor's colours,
       white balanced, to linear sRGB, by rows R, G, B (each row sums to 1)
  lsc34 / lsc35 (lens shading): per light and temperature a gain for each of R, Gr, Gb and B at each point of
       a 17 x 13 grid laid over the sensor (corners on its corners, rows from the top)

and, of its white balance (Qualcomm's AWB), the reference lights (refPtV1): ten of them for every camera
of this phone, each as the sensor sees a grey under it, red over green and blue over green -- from the
bluest daylight to a candle, in the order 10000 K, D75, D65, D50 (whose gains are the AWB's first ones,
initDataV1), cool white and TL84 fluorescent tubes, U30, A (a filament lamp), horizon, candle. Each is
given the colour temperature that the tables above are picked by for it: its own, but 3800 K for U30, a
3000 K light without the infrared a filament gives -- as a white LED is -- whose tables are TL84's (the
wide camera under a warm white LED: its colour shading measured on a white sheet is TL84's table's to
within 3 %, the 2550-2900 K one's is 12 % off in red).

OUT.isp: "RWCISP02"; the number of the matrices' light ranges and per range { lux index from, to (two
floats), the number of temperature ranges, per range { CCT from, to, the matrix (9 floats) } }; the
same for the lens shading, with per temperature range { CCT from, to, R, Gr, Gb, B grids (17 x 13 floats
each) }; the number of reference lights (0 where there are not the ten) and each { R/G, B/G, CCT }.
Everything little-endian, counts as 32-bit words.
"""
import struct
import sys

GRID = 17 * 13

# Chromatix V3.5.1 control_var_type axes
AXIS_LUX = 0
AXIS_CCT = 6
AXIS_LED = 100


def symbols(data, v351=False):
    count = struct.unpack_from('<I', data, 0xa4)[0]
    entries = [struct.unpack_from('<3I', data, 0xa8 + 12 * i) for i in range(count)]
    table, table_sz = entries[0][1], entries[0][2]
    pool = entries[1][1]
    syms, ordered, at = {}, [], table
    if v351:
        end = table + table_sz
        while at + 0x3c <= end:
            sid = struct.unpack_from('<I', data, at)[0]
            name = data[at + 4:at + 0x2c].split(b'\0')[0].decode('latin1')
            _, ref, size, _ = struct.unpack_from('<4i', data, at + 0x2c)
            buf = data[pool + ref:pool + ref + size] if ref >= 0 and size > 0 else b''
            syms[sid] = (name, buf)
            ordered.append((sid, name, buf))
            at += 0x3c
    else:
        while at + 0x38 <= pool:
            sid = struct.unpack_from('<I', data, at)[0]
            name = data[at + 4:at + 0x24].split(b'\0')[0].decode('latin1')
            _, _, _, ref, size = struct.unpack_from('<5i', data, at + 0x24)
            buf = data[pool + ref:pool + ref + size]
            syms[sid] = (name, buf)
            ordered.append((sid, name, buf))
            at += 0x38
    return syms, ordered


def module_v301(syms, name, floats):
    """[(lux from, lux to, [(cct from, cct to, values)])] of the module's first tree, without the flash"""
    led = next(v for n, v in syms.values() if n == 'mod_%s_led_idx_data' % name)
    _, regions, sid = next(e for e in struct.iter_unpack('<3I', led) if e[0] == 0)
    out = []
    for i in range(regions):
        lux_from, lux_to, _, _, n, cct_sid = struct.unpack_from('<4f2I', syms[sid][1], 24 * i)
        cct = syms[cct_sid][1]
        size = len(cct) // n
        ranges = []
        for j in range(n):
            v = struct.unpack_from('<%df' % (2 + floats), cct, size * j)
            ranges.append((v[0], v[1], v[2:]))
        out.append((lux_from, lux_to, ranges))
    return out


def module_v351(syms, ordered, names, floats):
    """[(lux from, lux to, [(cct from, cct to, values)])] from a V3.5.1 trigger tree, without the flash"""
    idx = None
    for mod in names:
        target = 'mod_%s_trigger_data' % mod
        idx = next((i for i, (_, n, _) in enumerate(ordered) if n == target), None)
        if idx is not None:
            break
    if idx is None:
        sys.exit('camtuning.py: none of %s found in V3.5.1 tuning file' % ', '.join(names))
    cvt = None
    for j in range(idx - 1, max(-1, idx - 12), -1):
        if ordered[j][1] == 'control_var_type' and len(ordered[j][2]) >= 4:
            buf = ordered[j][2]
            cvt = struct.unpack('<%dI' % (len(buf) // 4), buf)
            break
    if cvt is None:
        sys.exit('camtuning.py: control_var_type missing before %s' % ordered[idx][1])

    def walk(buf, depth):
        axis = cvt[depth]
        nodes = list(struct.iter_unpack('<2f4I', buf))
        if axis == AXIS_LED:
            node = next((n for n in nodes if n[0] == 0.0 and n[1] == 0.0), nodes[0])
            return walk(syms[node[3]][1], depth + 1)
        if axis == AXIS_LUX:
            out = []
            for start, end, _, tsid, _, _ in nodes:
                out.append((start, end, walk(syms[tsid][1], depth + 1)))
            return out
        if axis == AXIS_CCT:
            ranges = []
            for start, end, _, _, _, rsid in nodes:
                reg = syms[rsid][1]
                vals = struct.unpack_from('<%df' % floats, reg, 0)
                ranges.append((start, end, vals))
            return ranges
        return walk(syms[nodes[0][3]][1], depth + 1)

    return walk(ordered[idx][2], 0)


# the colour temperature each of the ten reference lights picks the tables by (see above)
REFERENCE_CCTS = (10000, 7500, 6500, 5000, 4150, 4000, 3800, 2850, 2300, 1900)


def references(syms):
    """[(R/G, B/G, CCT)] of the AWB's reference lights, or [] where they are not the ten known"""
    v = next((v for n, v in syms.values() if n == 'refPtV1'), None)
    if v is None:
        return []
    f = struct.unpack('<%df' % (len(v) // 4), v)
    points = [(f[i], f[i + 1]) for i in range(6, len(f) - 1, 2) if f[i] > 0 and f[i + 1] > 0]
    if len(points) != len(REFERENCE_CCTS):
        return []
    return [(rg, bg, cct) for (rg, bg), cct in zip(points, REFERENCE_CCTS)]


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    data = open(sys.argv[1], 'rb').read()
    v301 = b'Parameter Parser V3.0.1' in data[:0x60]
    v351 = b'Parameter Parser V3.5.1' in data[:0x60]
    if not data.startswith(b'QTI Chromatix Header') or not (v301 or v351):
        sys.exit('camtuning.py: not a tuning file of the kind known here')
    syms, ordered = symbols(data, v351=v351)
    if v351:
        ccm = module_v351(syms, ordered, ('cc13',), 9)
        lsc = module_v351(syms, ordered, ('lsc35', 'lsc34'), 4 * GRID)
    else:
        ccm = module_v301(syms, 'cc13', 9)
        lsc = module_v301(syms, 'lsc34', 4 * GRID)
    refs = references(syms)

    for what, tree in (('colour matrix', ccm), ('lens shading', lsc)):
        for lux_from, lux_to, ranges in tree:
            for cct_from, cct_to, v in ranges:
                if what == 'colour matrix':
                    shown = ' '.join('%.3f' % x for x in v)
                else:
                    corners = [v[c * GRID] for c in range(4)]
                    shown = 'corner gains R %.2f Gr %.2f Gb %.2f B %.2f' % tuple(corners)
                print('%-13s lux index %4.0f-%-4.0f CCT %5.0f-%-5.0f %s' % (what, lux_from, lux_to, cct_from, cct_to, shown))
    for rg, bg, cct in refs:
        print('reference light R/G %.3f B/G %.3f, tables of %.0f K' % (rg, bg, cct))
    if sys.argv[2] == '-':
        return

    out = bytearray(b'RWCISP02')
    for tree in (ccm, lsc):
        out += struct.pack('<I', len(tree))
        for lux_from, lux_to, ranges in tree:
            out += struct.pack('<2fI', lux_from, lux_to, len(ranges))
            for cct_from, cct_to, v in ranges:
                out += struct.pack('<2f%df' % len(v), cct_from, cct_to, *v)
    out += struct.pack('<I', len(refs))
    for ref in refs:
        out += struct.pack('<3f', *ref)
    open(sys.argv[2], 'wb').write(out)


main()
