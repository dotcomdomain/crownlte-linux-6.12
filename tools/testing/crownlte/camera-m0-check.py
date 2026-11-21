#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Camera M0 consistency check (host only, no build needed).

Compares four independent statements of the camera M0 sysfs layout:
  1. the driver tables (drivers/misc/crownlte-camera-sysfs.c: cam_attrs,
     the per-device groups, cam_devs, cam_id_props) with the IDs taken from
     the DT include (exynos9810-crownlte-camera-m0.dtsi);
  2. the KUnit expectation (crownlte-camera-sysfs-test.c: cam_expected,
     cam_expected_devs, cam_absent) and the KUnit overlay
     (crownlte-camera-sysfs-test.dtso);
  3. the doc tables in Documentation/crownlte/camera-m0.md (between the
     camera-m0-files and camera-m0-absent markers);
  4. the DTS files that must include the camera dtsi (and the two that
     must not).
Usage: camera-m0-check.py [<kernel tree>]   (default: this tree)
       camera-m0-check.py --selftest [<kernel tree>]
Exit 0 and "PASS" when everything agrees.
"""

import ast
import os
import re
import sys

DTS_DIR = 'arch/arm64/boot/dts/exynos'
DTSI = 'exynos9810-crownlte-camera-m0.dtsi'
WITH = ['exynos9810-crownlte-int14.dts',
        'exynos9810-crownlte-romram-v23a-int16-chg.dts',
        'exynos9810-crownlte-romram-v23a-int16-gates.dts',
        'exynos9810-crownlte-romram-v23a-int16-poweroff.dts',
        'exynos9810-crownlte-romram-v23a-int16-sleepu.dts']
WITHOUT = ['exynos9810-crownlte-romram-v23a-int16-mm0a.dts',
           'exynos9810-crownlte-romram-v23a-int16-mm0a-ref.dts']


class CheckError(Exception):
    pass


def read(root, rel):
    with open(os.path.join(root, rel), encoding='utf-8') as f:
        return f.read()


def cstr(lit):
    """C string literal (with escapes) -> Python str."""
    return ast.literal_eval(lit)


def strip_c_comments(s):
    return re.sub(r'/\*.*?\*/', ' ', s, flags=re.S)


def dt_ids(text):
    """crownlte,*-sensor-id = <n>; -> {prop: int} for the one node."""
    ids = {}
    for m in re.finditer(r'(crownlte,[a-z0-9]+-sensor-id)\s*=\s*<\s*(0x[0-9a-fA-F]+|\d+)\s*>\s*;', text):
        if m.group(1) in ids:
            raise CheckError('duplicate %s' % m.group(1))
        ids[m.group(1)] = int(m.group(2), 0)
    if 'compatible = "crownlte,camera-sysfs";' not in text:
        raise CheckError('no crownlte,camera-sysfs compatible')
    return ids


def driver_layout(src, ids):
    s = strip_c_comments(src)
    flat = re.sub(r'\s+', ' ', s)
    defines = {m.group(1): cstr(m.group(2))
               for m in re.finditer(r'#define (CAM_\w+)\s+("(?:[^"\\]|\\.)*")', s)}
    props = {m.group(1): m.group(2) for m in
             re.finditer(r'\[(CAM_ID_\w+)\]\s*=\s*"([^"]+)"', flat)}
    attrs = {}
    for m in re.finditer(r'\[(CA_\w+)\] = CAM_ID_ATTR\((\w+), (CAM_ID_\w+)\)', flat):
        val = ids[props[m.group(3)]]
        attrs[m.group(1)] = (m.group(2), 0o444, '%d\n' % val, False)
    for m in re.finditer(r'\[(CA_\w+)\] = CAM_TEXT_ATTR\((\w+), (0[0-7]+), (\w+), (\w+|"(?:[^"\\]|\\.)*")\)', flat):
        text = cstr(m.group(5)) if m.group(5).startswith('"') else defines[m.group(5)]
        attrs[m.group(1)] = (m.group(2), int(m.group(3), 8), text, m.group(4) != 'NULL')
    groups = {}
    for m in re.finditer(r'static struct attribute \*cam_(\w+)_attrs\[\] = \{(.*?)\};', flat):
        groups[m.group(1)] = re.findall(r'&cam_attrs\[(CA_\w+)\]\.dattr\.attr', m.group(2))
    devs = re.findall(r'\{ "(\w+)", cam_(\w+)_groups \}', flat)
    if not devs or not attrs:
        raise CheckError('driver tables not found')
    rows = set()
    used = []
    for dev, grp in devs:
        for ca in groups[grp]:
            name, mode, text, store = attrs[ca]
            if bool(mode & 0o222) != store:
                raise CheckError('%s/%s: mode %o vs store %s' % (dev, name, mode, store))
            rows.add((dev, name, mode, text))
            used.append(ca)
    if sorted(used) != sorted(attrs) or len(used) != len(set(used)):
        raise CheckError('attribute table and groups disagree: %s vs %s' % (sorted(used), sorted(attrs)))
    num = re.search(r'enum cam_attr_index \{(.*?)\}', flat).group(1)
    enum = [x.strip() for x in num.split(',') if x.strip()]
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
        content = c[3].strip('`')
        rows.add((c[0], c[1].strip('`'), int(c[2].strip('`'), 8), cstr(content)))
    absent = {(c[0], c[1].strip('`')) for c in section('camera-m0-absent')}
    return rows, absent


def check(root):
    dts = os.path.join(root, DTS_DIR)
    dtsi_ids = dt_ids(read(dts, DTSI))
    overlay_ids = dt_ids(read(root, 'drivers/misc/crownlte-camera-sysfs-test.dtso'))
    if dtsi_ids != overlay_ids:
        raise CheckError('DT include %s and KUnit overlay %s differ' % (dtsi_ids, overlay_ids))
    want = {'crownlte,rear-sensor-id': 36, 'crownlte,front-sensor-id': 31,
            'crownlte,rear2-sensor-id': 33, 'crownlte,secure-sensor-id': 306}
    if dtsi_ids != want:
        raise CheckError('DT IDs %s are not the 4.9 values %s' % (dtsi_ids, want))
    drv_rows, drv_devs = driver_layout(read(root, 'drivers/misc/crownlte-camera-sysfs.c'), dtsi_ids)
    ku_rows, ku_devs, ku_absent = kunit_layout(read(root, 'drivers/misc/crownlte-camera-sysfs-test.c'))
    doc_rows, doc_absent = doc_tables(read(root, 'Documentation/crownlte/camera-m0.md'))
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
        if read(dts, f).count(inc) != 1:
            raise CheckError('%s does not include %s once' % (f, DTSI))
    for f in WITHOUT:
        if inc in read(dts, f):
            raise CheckError('%s must not include %s' % (f, DTSI))
    return len(drv_rows), len(drv_devs), len(ku_absent)


def selftest(root):
    """Each mutation must make check() fail (the checker is not vacuous)."""
    real = read
    muts = [
        ('drivers/misc/crownlte-camera-sysfs.c', 'rear_flash, 0664', 'rear_flash, 0644'),
        ('drivers/misc/crownlte-camera-sysfs.c', '"NULL NG_CD3\\n"', '"NULL NG_CD3"'),
        ('drivers/misc/crownlte-camera-sysfs.c', '\t&cam_attrs[CA_REAR2_CAMFW].dattr.attr,\n', ''),
        ('drivers/misc/crownlte-camera-sysfs.c', '{ "secure",\tcam_secure_groups },', ''),
        ('drivers/misc/crownlte-camera-sysfs-test.c', '"rear2_sensorid",   0444, "33\\n"', '"rear2_sensorid",   0444, "36\\n"'),
        ('drivers/misc/crownlte-camera-sysfs-test.c', '{ "rear",  "fw_update" },', ''),
        ('drivers/misc/crownlte-camera-sysfs-test.dtso', '<306>', '<307>'),
        ('Documentation/crownlte/camera-m0.md', '| `ssrm_camera_info` | `0644` |', '| `ssrm_camera_info` | `0664` |'),
        ('Documentation/crownlte/camera-m0.md', '| secure | `secure_sensorid` |', '| rear | `secure_sensorid` |'),
        (DTS_DIR + '/' + DTSI, '<31>', '<30>'),
        (DTS_DIR + '/' + WITH[2], '#include "%s"\n' % DTSI, ''),
    ]
    bad = 0
    for path, old, new in muts:
        def mread(r, rel, path=path, old=old, new=new):
            text = real(r, rel)
            if os.path.normpath(os.path.join(r, rel)) == os.path.normpath(os.path.join(root, path)):
                if text.count(old) != 1:
                    raise SystemExit('selftest: mutation anchor not unique in %s: %r' % (path, old))
                text = text.replace(old, new)
            return text
        globals()['read'] = mread
        try:
            check(root)
            print('selftest: mutation NOT detected: %s %r -> %r' % (path, old, new))
            bad += 1
        except (CheckError, KeyError, AttributeError, ValueError, SyntaxError) as e:
            print('selftest: detected (%s): %s' % (type(e).__name__, str(e)[:100]))
        finally:
            globals()['read'] = real
    return bad, len(muts)


def main():
    args = sys.argv[1:]
    st = bool(args) and args[0] == '--selftest'
    if st:
        args = args[1:]
    root = args[0] if args else os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../..'))
    try:
        n, d, a = check(root)
    except CheckError as e:
        print('FAIL: %s' % e)
        return 1
    print('camera-m0-check: %d files on %d devices and %d absent files agree '
          '(driver, KUnit, doc, DT)' % (n, d, a))
    if st:
        bad, total = selftest(root)
        print('selftest: %d/%d mutations detected' % (total - bad, total))
        if bad:
            print('FAIL')
            return 1
    print('PASS')
    return 0


if __name__ == '__main__':
    sys.exit(main())
