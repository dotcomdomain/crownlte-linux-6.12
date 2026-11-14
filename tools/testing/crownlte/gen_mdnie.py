#!/usr/bin/env python3
"""Generate dpu_9810/panel_mdnie_tables.h from the 4.9
s6e3ha8_crown_a3_s0_panel_mdnie.h: the data arrays copied verbatim (renamed
crown_a3_s0_* -> md_*, made const, designators prefixed MD_)."""
import hashlib, re, sys

src, out = sys.argv[1], sys.argv[2]
text = open(src).read()
sha = hashlib.sha256(text.encode()).hexdigest()

MULTI = ['ui', 'video', 'camera', 'gallery', 'vt', 'browser', 'ebook',
         'video_enhancer', 'video_enhancer_third']
SINGLE = ['email', 'game_low', 'game_mid', 'game_high', 'hmd_8', 'hmd_16',
          'negative', 'color_blind', 'screen_curtain', 'grayscale',
          'grayscale_negative', 'color_blind_hbm', 'bypass', 'hbm',
          'night', 'color_lens', 'light_notification']
names = (['mdnie_%s_table' % n for n in MULTI] + ['mdnie_%s_table' % n for n in SINGLE] +
         ['mdnie_hmd_table', 'mdnie_hdr_table', 'adjust_ldu_table',
          'night_mode_table', 'color_lens_table'])

lines = text.split('\n')
res = []
for n in names:
    pat = re.compile(r'^static unsigned char crown_a3_s0_%s\[' % re.escape(n))
    idx = [i for i, l in enumerate(lines) if pat.match(l)]
    if len(idx) != 1:
        sys.exit('array %s found %d times' % (n, len(idx)))
    i = idx[0]
    blk = []
    while True:
        blk.append(lines[i])
        if lines[i] == '};':
            break
        i += 1
    b = '\n'.join(blk)
    b = b.replace('static unsigned char crown_a3_s0_', 'static const u8 md_')
    for a, r in [('[MODE_MAX]', '[MD_MODE_MAX]'), ('[S6E3HA8_MDNIE_LEN]', '[MD_LEN]'),
                 ('[HMD_MDNIE_MAX]', '[MD_HMD_MAX]'), ('[HDR_MAX]', '[MD_HDR_MAX]'),
                 ('[MAX_LDU_MODE]', '[MD_LDU_MAX]'), ('[MAX_NIGHT_LEVEL]', '[MD_NIGHT_LEVEL_MAX]'),
                 ('[S6E3HA8_NIGHT_MODE_LEN]', '[MD_NIGHT_LEN]'),
                 ('[COLOR_LENS_COLOR_MAX]', '[MD_LENS_COLOR_MAX]'),
                 ('[COLOR_LENS_LEVEL_MAX]', '[MD_LENS_LEVEL_MAX]'),
                 ('[S6E3HA8_COLOR_LENS_LEN]', '[MD_LENS_LEN]')]:
        b = b.replace(a, r)
    b = re.sub(r'\[(DYNAMIC|STANDARD|NATURAL|MOVIE|AUTO|HMD_3000K|HMD_4000K|HMD_5000K|'
               r'HMD_6500K|HMD_7500K|HDR_1|HDR_2|HDR_3)\] =', r'[MD_\1] =', b)
    b = re.sub(r'//\s*(.*)', r'/* \1 */', b)
    if re.search(r'\[[A-Z_]+\]', b.replace('[MD_', '')):
        sys.exit('unconverted symbol in %s' % n)
    res.append(b)

afc = re.search(r'static u8 CROWN_A3_S0_AFC_ON\[S6E3HA8_AFC_LEN \+ 1\] = \{\s*S6E3HA8_AFC_REG,(.*?)\};',
                text, re.S).group(1)
afc_bytes = re.findall(r'0x[0-9A-Fa-f]{2}', afc)
if len(afc_bytes) != 44:
    sys.exit('AFC on: %d bytes' % len(afc_bytes))

def num(name):
    m = re.search(r'#define\s+S6E3HA8_CROWN_A3_S0_%s\s+\((-?\d+)\)' % name, text)
    return int(m.group(1))

def blkof(start, end):
    m = re.search(re.escape(start) + r'(.*?)' + re.escape(end), text, re.S)
    return m.group(1)

vtx = blkof('.vtx = {', '.num_ldu_mode')
vrows = re.findall(r'\[CCRD_PT_(NONE|\d)\] = \{ (0x[0-9a-f]{2}), (0x[0-9a-f]{2}), (0x[0-9a-f]{2}) \}', vtx)
if len(vrows) != 20:
    sys.exit('vtx rows %d' % len(vrows))
cx = int(re.search(r'\.cal_x_center = (\d+)', text).group(1))
cy = int(re.search(r'\.cal_y_center = (\d+)', text).group(1))
cb = int(re.search(r'\.cal_boundary_center = (\d+)', text).group(1))

o = []
o.append('/* SPDX-License-Identifier: GPL-2.0 */')
o.append('/*')
o.append(' * GENERATED - do not edit. S6E3HA8 "crown_a3_s0" mDNIe tables, copied')
o.append(' * verbatim from the owner\'s 4.9 kernel (/root/crownlte-hid-kernel)')
o.append(' * drivers/video/fbdev/exynos/panel/s6e3ha8/s6e3ha8_crown_a3_s0_panel_mdnie.h')
o.append(' * sha256 %s' % sha)
o.append(' * by gen_mdnie.py (see Documentation/crownlte/panel-mdnie.md); renamed')
o.append(' * crown_a3_s0_* -> md_*, const. Each row: DF 55 bytes, DE 187, DD 19.')
o.append(' * Only included by panel_mdnie.c.')
o.append(' */')
o.append('#ifndef __DPU9810_PANEL_MDNIE_TABLES_H__')
o.append('#define __DPU9810_PANEL_MDNIE_TABLES_H__')
o.append('')
o.append('#define MD_LINE_0_NUM\t(%d)' % num('LINE_0_NUM'))
o.append('#define MD_LINE_0_DEN\t(%d)' % num('LINE_0_DEN'))
o.append('#define MD_LINE_0_CON\t(%d)' % num('LINE_0_CON'))
o.append('#define MD_LINE_1_NUM\t(%d)' % num('LINE_1_NUM'))
o.append('#define MD_LINE_1_DEN\t(%d)' % num('LINE_1_DEN'))
o.append('#define MD_LINE_1_CON\t(%d)' % num('LINE_1_CON'))
o.append('')
o.append('/* quadrant coefficients a..h, Q1..Q4 */')
o.append('static const int md_coef[4][8] = {')
for q in range(1, 5):
    o.append('\t{ %s },' % ', '.join(str(num('COEFF_Q%d_%s' % (q, c))) for c in 'ABCDEFGH'))
o.append('};')
o.append('')
o.append('#define MD_CAL_X_CENTER\t\t%d' % cx)
o.append('#define MD_CAL_Y_CENTER\t\t%d' % cy)
o.append('#define MD_CAL_BOUNDARY_CENTER\t%d' % cb)
o.append('')
o.append('/* [WCRD_TYPE_ADAPTIVE, WCRD_TYPE_D65][CCRD_PT_NONE..9][r, g, b] */')
o.append('static const u8 md_vtx[2][10][3] = {')
for t in range(2):
    o.append('\t{')
    for r in vrows[t * 10:(t + 1) * 10]:
        o.append('\t\t{ %s, %s, %s },\t/* %s */' % (r[1], r[2], r[3], r[0]))
    o.append('\t},')
o.append('};')
o.append('')
o.append('/* CROWN_A3_S0_AFC_ON without the E2 register byte; ROI at 32..43 */')
o.append('static const u8 md_afc_on[MD_AFC_LEN] = {')
for i in range(0, 44, 16):
    o.append('\t' + ', '.join(afc_bytes[i:i + 16]) + ',')
o.append('};')
o.append('')
o.append('\n\n'.join(res))
o.append('')
o.append('#endif /* __DPU9810_PANEL_MDNIE_TABLES_H__ */')
open(out, 'w').write('\n'.join(o) + '\n')
print('ok', sha)
