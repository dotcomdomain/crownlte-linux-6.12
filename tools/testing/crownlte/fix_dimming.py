#!/usr/bin/env python3
"""
Minimal, mechanical edits that let the verbatim 4.9 dimming.c/dimming.h
build W=1-clean inside the 6.12 DPU module (no computation changed):
 - every function and table not declared in dimming.h becomes static
   (__maybe_unused: the 4.9 parser/print helpers are not all called);
 - the functions dimming.h declares get a panel49_ prefix (macros at the
   top of dimming.h), so nothing collides with kernel symbols;
 - in_range() (dimming.h) -> dim_in_range(): the kernel has an in_range();
 - the PANEL49_DIMMING switch (already in dimming.h) enables the API.
Re-runnable on the pristine 4.9 copies.
"""
import re
import sys

D = sys.argv[1]
h = open(D + "/dimming.h").read()
c = open(D + "/dimming.c").read()

API = ["init_dimming_info", "init_dimming_mtp", "init_dimming_hbm_info", "interpolation",
       "disp_round", "disp_div64", "disp_pow", "disp_div64_round", "process_dimming",
       "gamma_table_interpolation", "get_dimming_gamma", "print_dimming_info",
       "tag_name", "global_dim_info_name", "dim_lut_field_name", "color_name",
       "volt_src_name"]

if "panel49_" not in h:
    ren = "\n".join("#define %s panel49_%s" % (n, n) for n in API)
    h = h.replace("#define _DIMMING_H_\n", "#define _DIMMING_H_\n\n"
                  "/* crownlte sleep-2 (6.12): exported names of this 4.9 copy */\n" + ren + "\n", 1)
h = re.sub(r"\bin_range\b", "dim_in_range", h)
c = re.sub(r"\bin_range\b", "dim_in_range", c)

# non-static, non-API function definitions at column 0 -> static __maybe_unused
def fix_fn(m):
    line = m.group(0)
    name = m.group(2)
    if name in API:
        return line
    return "static __maybe_unused " + line

c = re.sub(r"^((?:s64|int|void|bool|u64|s32|u32|enum gamma_degree|struct \w+ \*)\s+\*?)(\w+)\(",
           fix_fn, c, flags=re.M)
# the one table dimming.h does not declare
c = re.sub(r"^const char \*tp_lut_field_name\[\]",
           "static const char *tp_lut_field_name[] __maybe_unused", c, flags=re.M)
open(D + "/dimming.h", "w").write(h)
open(D + "/dimming.c", "w").write(c)
print("dimming.c: static helpers:", len(re.findall(r"^static __maybe_unused", c, re.M)))
