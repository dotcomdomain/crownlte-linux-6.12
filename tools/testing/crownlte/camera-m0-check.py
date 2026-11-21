#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Camera M0 consistency check (host only).

Compares independent statements of the camera M0 sysfs layout:
  1. the driver tables (drivers/misc/crownlte-camera-sysfs.c: cam_attrs, the
     per-device groups, cam_devs, cam_id_props, the OF compatible);
  2. the KUnit expectation (crownlte-camera-sysfs-test.c: cam_expected,
     cam_expected_devs, cam_absent) and the KUnit overlays;
  3. the doc tables in Documentation/crownlte/camera-m0.md (between the
     camera-m0-files and camera-m0-absent markers);
  4. the DT binding (compatible, properties, required list);
  5. the DT include and the DTS files that must (and must not) include it;
  6. with --dtb-dir: the BUILT DTBs, parsed from the flattened tree, with
     the exact property bytes; the sysfs bytes the driver prints for those
     IDs ("%d\\n") must equal the doc and KUnit contents byte for byte.
Usage: camera-m0-check.py [--selftest] [--dtb-dir DIR] [<kernel tree>]
Exit 0 and "PASS" when everything agrees.
"""

import ast
import os
import re
import struct
import sys

DTS_DIR = 'arch/arm64/boot/dts/exynos'
DTSI = 'exynos9810-crownlte-camera-m0.dtsi'
DRIVER = 'drivers/misc/crownlte-camera-sysfs.c'
KTEST = 'drivers/misc/crownlte-camera-sysfs-test.c'
OVERLAY_DIR = 'drivers/misc'
DOC = 'Documentation/crownlte/camera-m0.md'
BINDING = 'Documentation/devicetree/bindings/misc/samsung,crownlte-camera-sysfs.yaml'
COMPATIBLE = 'samsung,crownlte-camera-sysfs'
NODE = '/camera-sysfs'
WANT_IDS = {'samsung,rear-sensor-id': 36, 'samsung,front-sensor-id': 31,
            'samsung,rear2-sensor-id': 33, 'samsung,secure-sensor-id': 306}
WITH = ['exynos9810-crownlte-int14',
        'exynos9810-crownlte-romram-v23a-int16-chg',
        'exynos9810-crownlte-romram-v23a-int16-gates',
        'exynos9810-crownlte-romram-v23a-int16-poweroff',
        'exynos9810-crownlte-romram-v23a-int16-sleepu']
WITHOUT = ['exynos9810-crownlte-romram-v23a-int16-mm0a',
           'exynos9810-crownlte-romram-v23a-int16-mm0a-ref']


class CheckError(Exception):
    pass


def read_text(root, rel):
    with open(os.path.join(root, rel), encoding='utf-8') as f:
        return f.read()


def read_bytes(path):
    with open(path, 'rb') as f:
        return f.read()


# Indirection so --selftest can mutate inputs in memory.
IO = {'text': read_text, 'bytes': read_bytes}


def text(root, rel):
    return IO['text'](root, rel)


def cstr(lit):
    """C string literal (with escapes) -> bytes."""
    return ast.literal_eval(lit).encode('latin-1')


def strip_c_comments(s):
    return re.sub(r'/\*.*?\*/', ' ', s, flags=re.S)


def fdt_nodes(blob):
    """Flattened device tree -> {path: {prop: bytes}} (no libfdt needed)."""
    (magic, total, off_struct, off_strings, _rsv, version, _lc, _cpu,
     size_strings, size_struct) = struct.unpack_from('>10I', blob, 0)
    if magic != 0xd00dfeed or total != len(blob) or version < 17:
        raise CheckError('not a valid FDT (magic %#x, size %d/%d, v%d)' %
                         (magic, total, len(blob), version))
    strings = blob[off_strings:off_strings + size_strings]
    pos, end = off_struct, off_struct + size_struct
    nodes, stack = {}, []
    while pos < end:
        tok, = struct.unpack_from('>I', blob, pos)
        pos += 4
        if tok == 1:                                  # FDT_BEGIN_NODE
            z = blob.index(b'\0', pos)
            name = blob[pos:z].decode()
            pos = (z + 4) & ~3
            stack.append(name)
            path = '/' + '/'.join(s for s in stack if s)
            nodes[path] = {}
        elif tok == 2:                                # FDT_END_NODE
            stack.pop()
        elif tok == 3:                                # FDT_PROP
            ln, nameoff = struct.unpack_from('>II', blob, pos)
            pos += 8
            pname = strings[nameoff:strings.index(b'\0', nameoff)].decode()
            nodes['/' + '/'.join(s for s in stack if s)][pname] = blob[pos:pos + ln]
            pos = (pos + ln + 3) & ~3
        elif tok == 4:                                # FDT_NOP
            continue
        elif tok == 9:                                # FDT_END
            break
        else:
            raise CheckError('bad FDT token %d' % tok)
    return nodes


def dtb_check(blob, name, expect_node):
    """Exact bytes of the camera node; returns the IDs or None."""
    nodes = fdt_nodes(blob)
    comp = (COMPATIBLE + '\0').encode()
    holders = [p for p, props in nodes.items()
               if COMPATIBLE.encode() in props.get('compatible', b'').split(b'\0')]
    if not expect_node:
        if holders:
            raise CheckError('%s must not have %s (found %s)' % (name, COMPATIBLE, holders))
        return None
    if holders != [NODE]:
        raise CheckError('%s: %s nodes %s, want exactly [%s]' % (name, COMPATIBLE, holders, NODE))
    props = nodes[NODE]
    want = {'compatible': comp}
    want.update({k: struct.pack('>I', v) for k, v in WANT_IDS.items()})
    if props != want:
        raise CheckError('%s %s: properties %r, want %r' % (name, NODE, props, want))
    return {k: struct.unpack('>I', v)[0] for k, v in props.items() if k != 'compatible'}


def dt_source_ids(src, what):
    ids = {}
    for m in re.finditer(r'(samsung,[a-z0-9]+-sensor-id)\s*=\s*<\s*(0x[0-9a-fA-F]+|\d+)\s*>\s*;', src):
        if m.group(1) in ids:
            raise CheckError('%s: duplicate %s' % (what, m.group(1)))
        ids[m.group(1)] = int(m.group(2), 0)
    if src.count('compatible = "%s";' % COMPATIBLE) != 1:
        raise CheckError('%s: not exactly one %s compatible' % (what, COMPATIBLE))
    return ids


def driver_layout(src, ids):
    s = strip_c_comments(src)
    flat = re.sub(r'\s+', ' ', s)
    if re.findall(r'\.compatible = "([^"]+)"', flat) != [COMPATIBLE]:
        raise CheckError('driver OF match is not exactly %s' % COMPATIBLE)
    defines = {m.group(1): cstr(m.group(2))
               for m in re.finditer(r'#define (CAM_\w+)\s+("(?:[^"\\]|\\.)*")', s)}
    props = {m.group(1): m.group(2) for m in
             re.finditer(r'\[(CAM_ID_\w+)\]\s*=\s*"([^"]+)"', flat)}
    if set(props.values()) != set(WANT_IDS):
        raise CheckError('driver properties %s' % sorted(props.values()))
    m = re.search(r'sysfs_emit\(buf, ("(?:[^"\\]|\\.)*"), \(int\)cam->id\[', flat)
    if not m:
        raise CheckError('driver sensor-ID sysfs_emit format not found')
    idfmt = cstr(m.group(1))
    if idfmt != b'%d\n':
        raise CheckError('driver sensor-ID format %r, want %r (4.9)' % (idfmt, b'%d\n'))
    attrs = {}
    for m in re.finditer(r'\[(CA_\w+)\] = CAM_ID_ATTR\((\w+), (CAM_ID_\w+)\)', flat):
        val = ids[props[m.group(3)]]
        attrs[m.group(1)] = (m.group(2), 0o444, idfmt % val, False)
    for m in re.finditer(r'\[(CA_\w+)\] = CAM_TEXT_ATTR\((\w+), (0[0-7]+), (\w+), (\w+|"(?:[^"\\]|\\.)*")\)', flat):
        t = cstr(m.group(5)) if m.group(5).startswith('"') else defines[m.group(5)]
        attrs[m.group(1)] = (m.group(2), int(m.group(3), 8), t, m.group(4) != 'NULL')
    groups = {}
    for m in re.finditer(r'static struct attribute \*cam_(\w+)_attrs\[\] = \{(.*?)\};', flat):
        groups[m.group(1)] = re.findall(r'&cam_attrs\[(CA_\w+)\]\.dattr\.attr', m.group(2))
    devs = re.findall(r'\{ "(\w+)", cam_(\w+)_groups \}', flat)
    if not devs or not attrs:
        raise CheckError('driver tables not found')
    rows, used = set(), []
    for dev, grp in devs:
        for ca in groups[grp]:
            name, mode, content, store = attrs[ca]
            if bool(mode & 0o222) != store:
                raise CheckError('%s/%s: mode %o vs store %s' % (dev, name, mode, store))
            rows.add((dev, name, mode, content))
            used.append(ca)
    if sorted(used) != sorted(attrs) or len(used) != len(set(used)):
        raise CheckError('attribute table and groups disagree')
    enum = [x.strip() for x in re.search(r'enum cam_attr_index \{(.*?)\}', flat).group(1).split(',') if x.strip()]
    if enum[-1] != 'CA_NUM' or sorted(enum[:-1]) != sorted(attrs):
        raise CheckError('enum cam_attr_index does not match the table')
    return rows, [d for d, _ in devs]


def kunit_layout(src):
    flat = re.sub(r'\s+', ' ', strip_c_comments(src))
    body = re.search(r'cam_expected\[\] = \{(.*?)\};', flat).group(1)
    rows = set()
    for m in re.finditer(r'\{ "(\w+)", "(\w+)", (0[0-7]+), ("(?:[^"\\]|\\.)*") \}', body):
        rows.add((m.group(1), m.group(2), int(m.group(3), 8), cstr(m.group(4))))
    devs = re.findall(r'"(\w+)"', re.search(r'cam_expected_devs\[\] = \{(.*?)\};', flat).group(1))
    absent = set(re.findall(r'\{ "(\w+)", "(\w+)" \}',
                            re.search(r'\} cam_absent\[\] = \{(.*?)\};', flat).group(1)))
    return rows, devs, absent


def doc_tables(doc):
    def section(tag):
        m = re.search(r'<!-- %s begin -->(.*?)<!-- %s end -->' % (tag, tag), doc, re.S)
        if not m:
            raise CheckError('doc marker %s missing' % tag)
        out = []
        for line in m.group(1).splitlines():
            cells = [c.strip() for c in line.strip().strip('|').split('|')]
            if len(cells) < 2 or set(cells[0]) <= set('-: ') or cells[0] in ('Device', ''):
                continue
            out.append(cells)
        return out
    rows = set()
    for c in section('camera-m0-files'):
        rows.add((c[0], c[1].strip('`'), int(c[2].strip('`'), 8), cstr(c[3].strip('`'))))
    absent = {(c[0], c[1].strip('`')) for c in section('camera-m0-absent')}
    return rows, absent


def binding_check(y):
    if not re.search(r'^\s+const: %s$' % re.escape(COMPATIBLE), y, re.M):
        raise CheckError('binding compatible is not %s' % COMPATIBLE)
    props = set(re.findall(r'^  (samsung,[a-z0-9-]+):$', y, re.M))
    req = set(re.findall(r'^  - (samsung,[a-z0-9-]+)$', y, re.M))
    if props != set(WANT_IDS) or req != set(WANT_IDS):
        raise CheckError('binding properties %s / required %s' % (sorted(props), sorted(req)))
    if 'additionalProperties: false' not in y or y.count('minimum: 1') != 4:
        raise CheckError('binding must forbid extra properties and ID 0')


def overlay_check(root):
    names = sorted(f for f in os.listdir(os.path.join(root, OVERLAY_DIR))
                   if f.startswith('crownlte-camera-sysfs-test') and f.endswith('.dtso'))
    if len(names) != 5:
        raise CheckError('expected 5 KUnit overlays, found %s' % names)
    good = None
    for n in names:
        src = text(root, os.path.join(OVERLAY_DIR, n))
        for node in re.findall(r'^\t([a-z0-9-]+) \{', src, re.M):
            if not node.startswith('kunit-crownlte-camera-sysfs'):
                raise CheckError('%s adds node %s: test nodes must not reuse a real name' % (n, node))
        if n == 'crownlte-camera-sysfs-test.dtso':
            good = dt_source_ids(src, n)
    return good


def check(root, dtb_dir=None):
    dts = os.path.join(root, DTS_DIR)
    dtsi_ids = dt_source_ids(text(root, os.path.join(DTS_DIR, DTSI)), DTSI)
    overlay_ids = overlay_check(root)
    for what, ids in (('DT include', dtsi_ids), ('KUnit overlay', overlay_ids)):
        if ids != WANT_IDS:
            raise CheckError('%s IDs %s are not the 4.9 values %s' % (what, ids, WANT_IDS))
    binding_check(text(root, BINDING))
    drv_src = text(root, DRIVER)
    drv_rows, drv_devs = driver_layout(drv_src, dtsi_ids)
    ku_rows, ku_devs, ku_absent = kunit_layout(text(root, KTEST))
    doc_rows, doc_absent = doc_tables(text(root, DOC))
    for name, rows in (('KUnit', ku_rows), ('doc', doc_rows)):
        if rows != drv_rows:
            raise CheckError('driver vs %s: only driver %s; only %s %s' %
                             (name, sorted(drv_rows - rows), name, sorted(rows - drv_rows)))
    if sorted(ku_devs) != sorted(drv_devs):
        raise CheckError('devices: driver %s, KUnit %s' % (drv_devs, ku_devs))
    if ku_absent != doc_absent:
        raise CheckError('absent list: KUnit %s, doc %s' % (sorted(ku_absent), sorted(doc_absent)))
    if {(d, f) for d, f, _, _ in drv_rows} & ku_absent:
        raise CheckError('a file is both present and absent')
    inc = '#include "%s"' % DTSI
    for f in WITH:
        if text(dts, f + '.dts').count(inc) != 1:
            raise CheckError('%s.dts does not include %s once' % (f, DTSI))
    for f in WITHOUT:
        if inc in text(dts, f + '.dts'):
            raise CheckError('%s.dts must not include %s' % (f, DTSI))
    ndtb = 0
    if dtb_dir:
        for f in WITH + WITHOUT:
            blob = IO['bytes'](os.path.join(dtb_dir, f + '.dtb'))
            ids = dtb_check(blob, f + '.dtb', f in WITH)
            if ids is not None:
                rows, _ = driver_layout(drv_src, ids)
                if rows != doc_rows:
                    raise CheckError('%s.dtb: sysfs bytes from its IDs differ from the doc: %s' %
                                     (f, sorted(rows ^ doc_rows)))
            ndtb += 1
    return len(drv_rows), len(drv_devs), len(ku_absent), ndtb


def selftest(root, dtb_dir):
    """Each mutation must make check() fail (the checker is not vacuous)."""
    real_text, real_bytes = IO['text'], IO['bytes']

    def dtb_patch(blob):
        # Change 306 to 307 in the secure-sensor-id value (exact-bytes check).
        old = struct.pack('>I', 306)
        assert blob.count(old) == 1
        return blob.replace(old, struct.pack('>I', 307))

    muts = [
        (DRIVER, 'rear_flash, 0664', 'rear_flash, 0644'),
        (DRIVER, 'sysfs_emit(buf, "%d\\n", (int)cam->id', 'sysfs_emit(buf, "%d", (int)cam->id'),
        (DRIVER, '"NULL NG_CD3\\n"', '"NULL NG_CD3"'),
        (DRIVER, '\t&cam_attrs[CA_REAR2_CAMFW].dattr.attr,\n', ''),
        (DRIVER, '{ "secure",\tcam_secure_groups },', ''),
        (DRIVER, '{ .compatible = "samsung,crownlte-camera-sysfs" },', '{ .compatible = "crownlte,camera-sysfs" },'),
        (DRIVER, '"samsung,rear2-sensor-id"', '"crownlte,rear2-sensor-id"'),
        (KTEST, '"rear2_sensorid",   0444, "33\\n"', '"rear2_sensorid",   0444, "36\\n"'),
        (KTEST, '{ "rear",  "fw_update" },', ''),
        (OVERLAY_DIR + '/crownlte-camera-sysfs-test.dtso', '<306>', '<307>'),
        (OVERLAY_DIR + '/crownlte-camera-sysfs-test-two.dtso', '\tkunit-crownlte-camera-sysfs-2 {', '\tcamera-sysfs {'),
        (DOC, '| `ssrm_camera_info` | `0644` |', '| `ssrm_camera_info` | `0664` |'),
        (DOC, '| secure | `secure_sensorid` |', '| rear | `secure_sensorid` |'),
        (DOC, '| `"36\\n"` |', '| `"36"` |'),
        (BINDING, '  - samsung,front-sensor-id\n', ''),
        (BINDING, 'additionalProperties: false', 'additionalProperties: true'),
        (DTS_DIR + '/' + DTSI, '<31>', '<30>'),
        (DTS_DIR + '/' + WITH[2] + '.dts', '#include "%s"\n' % DTSI, ''),
    ]
    if dtb_dir:
        muts += [('DTB:' + WITH[0], None, None), ('DTB:' + WITHOUT[0], 'swap', None)]
    bad = 0
    for path, old, new in muts:
        def mtext(r, rel, path=path, old=old, new=new):
            s = real_text(r, rel)
            if os.path.normpath(os.path.join(r, rel)) == os.path.normpath(os.path.join(root, path)):
                if s.count(old) != 1:
                    raise SystemExit('selftest: anchor not unique in %s: %r' % (path, old))
                s = s.replace(old, new)
            return s

        def mbytes(p, path=path, old=old):
            b = real_bytes(p)
            if path.startswith('DTB:'):
                base = path[4:]
                if os.path.basename(p) == base + '.dtb':
                    if old == 'swap':      # an unchanged DTB that gained the node
                        return real_bytes(os.path.join(dtb_dir, WITH[0] + '.dtb'))
                    return dtb_patch(b)
            return b
        IO['text'], IO['bytes'] = mtext, mbytes
        try:
            check(root, dtb_dir)
            print('selftest: mutation NOT detected: %s %r -> %r' % (path, old, new))
            bad += 1
        except (CheckError, KeyError, AttributeError, ValueError, SyntaxError) as e:
            print('selftest: detected (%s): %s' % (type(e).__name__, str(e)[:110]))
        finally:
            IO['text'], IO['bytes'] = real_text, real_bytes
    return bad, len(muts)


def main():
    args = sys.argv[1:]
    st = '--selftest' in args
    if st:
        args.remove('--selftest')
    dtb_dir = None
    if '--dtb-dir' in args:
        i = args.index('--dtb-dir')
        dtb_dir = args[i + 1]
        del args[i:i + 2]
    root = args[0] if args else os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../..'))
    try:
        n, d, a, b = check(root, dtb_dir)
    except CheckError as e:
        print('FAIL: %s' % e)
        return 1
    print('camera-m0-check: %d files on %d devices, %d absent files and %d built DTBs agree '
          '(driver, KUnit, overlays, doc, binding, DT)' % (n, d, a, b))
    if st:
        bad, total = selftest(root, dtb_dir)
        print('selftest: %d/%d mutations detected' % (total - bad, total))
        if bad:
            print('FAIL')
            return 1
    print('PASS')
    return 0


if __name__ == '__main__':
    sys.exit(main())
