#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
crownlte audio A6 r3: check every name the Star-Madera card looks up against
the controls ASoC actually creates, generated from the source.

Nothing is typed in here. The controls, DAPM widgets and DAI stream widgets
come from the arrays the drivers register (cs47l92_snd_controls[],
cs47l92_dapm_widgets[], cs47l92_dai[], cs47l92_dapm_routes[], star-a5's and
abox-a5's arrays). Every macro is expanded from its #define in the source,
the ASoC widget/kcontrol macros of include/sound/soc-dapm.h included. Only
the soc.h control macros (SOC_SINGLE..., not parsed) count as leaves: their
first argument is the name.

DAPM kcontrol names follow 6.12 dapm_create_or_share_kcontrol() exactly
(A6 r3, Sol A6 R3-S2): a widget's control template is the kcontrol_new at
&kcontrol_news[i] (pointer identity: array and index). If another widget of
the same DAPM context (component) uses the same template, the control is
SHARED, named after the template (".name" of the kcontrol_new) and created
once. Otherwise: mux/demux -> the widget name; mixer, switch, pga, effect,
out_drv -> "<widget> <template>"; mixer_named_ctl -> the template;
no_wname_in_kcontrol_name drops the widget name. The component prefix
("ABOX ") comes on top.

When each name exists (A6 r2): component and card controls exist at
late_probe; DAPM kcontrols only after snd_soc_dapm_new_widgets(), which
snd_soc_bind_card() calls after late_probe.

Checks:
  W1 a5_wraps[] RULE_VOL entries: codec component controls, not .dapm
  W2 a5_wraps[] RULE_NONE_ONLY entries: codec DAPM kcontrols, marked .dapm
  R  card routes and ABOX routes connect existing widgets
  P  card pin switches name card widgets
  C  self-test capture paths: every widget exists, every hop is a route
  A  the 4.9 input mux aliases: their targets are codec DAPM kcontrols
  E  extcon-madera's forced pins exist in the codec
  H  the 141 HAL names: unresolved = exactly a5_amp_ctls[]
Options:
  --mutations       known-bad edits (incl. both A6 hardware/review failures)
                    must each fail
  --kcontrols LOG   compare the names the A5 self-test dumped on hardware
                    ("audio selftest A5: kcontrols: a | b | ...") with the
                    names computed here; report only
Exit 1 on any failure.
"""
import os
import re
import sys

MUTATE = None   # (file suffix, old, new) applied by --mutations

SRC = {
    "madera.h": "sound/soc/codecs/madera.h",
    "wm_adsp.h": "sound/soc/codecs/wm_adsp.h",
    "soc-dapm.h": "include/sound/soc-dapm.h",
    "madera.c": "sound/soc/codecs/madera.c",
    "cs47l92.c": "sound/soc/codecs/cs47l92.c",
    "star-a5.c": "sound/soc/samsung/crownlte/star-a5.c",
    "abox-a5.c": "sound/soc/samsung/crownlte/abox-a5.c",
    "extcon-madera.c": "drivers/extcon/extcon-madera.c",
}

TOKEN = re.compile(r'"(?:[^"\\]|\\.)*"|\'(?:[^\'\\]|\\.)*\'|\b(\w+)\s*\(')


def read(root, key):
    t = open(os.path.join(root, SRC[key])).read()
    if MUTATE and MUTATE[0] == key:
        assert t.count(MUTATE[1]) >= 1, MUTATE[1]
        t = t.replace(MUTATE[1], MUTATE[2], 1)
    return t


def strip_comments(t):
    out, i = [], 0
    pat = re.compile(r'"(?:[^"\\]|\\.)*"|\'(?:[^\'\\]|\\.)*\'|/\*.*?\*/|//[^\n]*', re.S)
    for m in pat.finditer(t):
        out.append(t[i:m.start()])
        tok = m.group(0)
        out.append(tok if tok[0] in "\"'" else " ")
        i = m.end()
    out.append(t[i:])
    return "".join(out)


def no_pp(t):
    t = t.replace("\\\n", " ")
    return re.sub(r"^[ \t]*#.*$", "", t, flags=re.M)


def parse_defines(text, macros):
    text = strip_comments(text).replace("\\\n", " ")
    for m in re.finditer(r"^[ \t]*#define\s+(\w+)\(([^)]*)\)\s*(.*)$", text, flags=re.M):
        params = [p.strip() for p in m.group(2).split(",") if p.strip()]
        macros[m.group(1)] = (params, m.group(3))


def skip_lit(t, j):
    q = t[j]
    j += 1
    while t[j] != q:
        j += 2 if t[j] == "\\" else 1
    return j + 1


def balanced(t, i):
    close = {"(": ")", "{": "}", "[": "]"}[t[i]]
    depth, j = 0, i
    while j < len(t):
        c = t[j]
        if c in "\"'":
            j = skip_lit(t, j)
            continue
        if c in "({[":
            depth += 1
        elif c in ")}]":
            depth -= 1
            if depth == 0:
                assert c == close, t[i:j + 1][:80]
                return j + 1
        j += 1
    raise ValueError("unbalanced: " + t[i:i + 80])


def split_top(t):
    out, depth, cur, i = [], 0, [], 0
    while i < len(t):
        c = t[i]
        if c in "\"'":
            k = skip_lit(t, i)
            cur.append(t[i:k])
            i = k
            continue
        if c in "({[":
            depth += 1
        elif c in ")}]":
            depth -= 1
        if c == "," and depth == 0:
            out.append("".join(cur).strip())
            cur = []
        else:
            cur.append(c)
        i += 1
    if "".join(cur).strip():
        out.append("".join(cur).strip())
    return out


def substitute(body, params, args):
    names, variadic = [], None
    for p in params:
        if p.endswith("..."):
            variadic = p[:-3].strip() or "__VA_ARGS__"
            names.append(variadic)
        else:
            names.append(p)
    vals = {}
    for k, n in enumerate(names):
        if n == variadic:
            vals[n] = ", ".join(args[k:])
            break
        vals[n] = args[k] if k < len(args) else ""
    out = re.sub(r"(?<!#)#\s*(\w+)",
                 lambda m: '"%s"' % vals[m.group(1)].strip().strip('"')
                 if m.group(1) in vals else m.group(0), body)
    out = re.sub(r"\b(\w+)\b", lambda m: vals.get(m.group(1), m.group(1)), out)
    return re.sub(r"\s*##\s*", "", out)


def expand(text, macros, depth=0):
    assert depth < 25
    out, i = [], 0
    for m in TOKEN.finditer(text):
        if m.start() < i:
            continue
        name = m.group(1)
        if name is None or name not in macros:
            continue
        start = m.end() - 1
        end = balanced(text, start)
        args = split_top(text[start + 1:end - 1])
        params, body = macros[name]
        out.append(text[i:m.start()])
        out.append(expand(substitute(body, params, args), macros, depth + 1))
        i = end
    out.append(text[i:])
    return "".join(out)


def top_level(t):
    """the file without function bodies ('{' right after ')' at depth 0)"""
    out, depth, i, last = [], 0, 0, ""
    while i < len(t):
        c = t[i]
        if c in "\"'":
            k = skip_lit(t, i)
            out.append(t[i:k])
            i = k
            last = "x"
            continue
        if c == "{" and depth == 0 and last == ")":
            i = balanced(t, i)
            out.append(";")
            last = ";"
            continue
        if c in "({[":
            depth += 1
        elif c in ")}]":
            depth -= 1
        out.append(c)
        if not c.isspace():
            last = c
        i += 1
    return "".join(out)


def strval(expr):
    parts = re.findall(r'"((?:[^"\\]|\\.)*)"', expr)
    if not parts or re.sub(r'"((?:[^"\\]|\\.)*)"', "", expr).strip():
        return None
    return "".join(parts)


def array(text, name):
    m = re.search(r"\b%s\s*\[[^\]]*\]\s*=\s*\{" % re.escape(name), text)
    assert m, name
    start = m.end() - 1
    return text[start + 1:balanced(text, start) - 1]


def fields(e):
    """designated initializers of a (compound) struct literal, top level"""
    e = re.sub(r"^\(\s*struct\s+\w+\s*\)\s*", "", e.strip())
    if not e.startswith("{"):
        return None
    f = {}
    for part in split_top(e[1:-1]):
        m = re.match(r"\.(\w+)\s*=\s*(.*)$", part, flags=re.S)
        if m:
            f[m.group(1)] = m.group(2).strip()
    return f


def elem_name(e):
    f = fields(e)
    if f is not None:
        return strval(f["name"]) if "name" in f else None
    m = re.match(r"(\w+)\s*\((.*)\)\s*$", e.strip(), flags=re.S)
    if m:   # a soc.h leaf (SOC_SINGLE...): first argument
        args = split_top(m.group(2))
        return strval(args[0]) if args else None
    return None


class Tables:
    def __init__(self, root):
        self.macros = {}
        for k in ("madera.h", "wm_adsp.h", "soc-dapm.h", "cs47l92.c", "madera.c",
                  "star-a5.c", "abox-a5.c"):
            parse_defines(read(root, k), self.macros)
        self.text = {k: no_pp(strip_comments(read(root, k)))
                     for k in ("madera.c", "cs47l92.c", "star-a5.c", "abox-a5.c", "extcon-madera.c")}
        # kcontrol templates (pointer identity: (array, index)) -> .name
        self.templates = {}
        for k in ("madera.c", "cs47l92.c", "abox-a5.c", "star-a5.c"):
            top = expand(top_level(self.text[k]), self.macros)
            for m in re.finditer(r"\bstruct\s+snd_kcontrol_new\s+(\w+)\s*(\[[^\]]*\])?\s*=\s*", top):
                rest = top[m.end():].lstrip()
                if rest.startswith("{") and m.group(2) is not None:
                    body = rest[1:balanced(rest, 0) - 1]
                    self.templates[m.group(1)] = [elem_name(x) for x in split_top(body) if x]
                elif rest.startswith("{"):
                    self.templates[m.group(1)] = [elem_name(rest[:balanced(rest, 0)])]
                else:
                    self.templates[m.group(1)] = [elem_name(rest[:rest.index(";")])]

    def elements(self, key, arr):
        return [e for e in split_top(expand(array(self.text[key], arr), self.macros)) if e]

    def controls(self, key, arr):
        out = []
        for e in self.elements(key, arr):
            n = elem_name(e)
            if n is None:
                raise SystemExit("cannot name control: " + e[:120])
            out.append(n)
        return out

    def widgets(self, key, arr):
        """(widget names, DAPM kcontrol names) of one DAPM context, 6.12 rules"""
        ws = []
        for e in self.elements(key, arr):
            f = fields(e)
            if f is None or "name" not in f:
                raise SystemExit("cannot parse widget: " + e[:120])
            name = strval(f["name"])
            wid = f.get("id", "").replace("snd_soc_dapm_", "")
            kc = f.get("kcontrol_news", "NULL").strip()
            num = f.get("num_kcontrols", "0").strip()
            keys = []
            if kc not in ("NULL", "") and num != "0":
                m = re.match(r"^&?\s*(\w+)\s*(?:\[\s*(\d+)\s*\])?$", kc)
                if not m:
                    raise SystemExit("template expression %r of %r" % (kc, name))
                base, idx = m.group(1), int(m.group(2) or 0)
                ma = re.match(r"ARRAY_SIZE\(\s*(\w+)\s*\)", num)
                n = len(self.templates[ma.group(1)]) if ma else int(num)
                keys = [(base, idx + i) for i in range(n)]
            nowname = re.search(r"no_wname_in_kcontrol_name", e) is not None
            ws.append((name, wid, keys, nowname))
        use = {}
        for name, wid, keys, _ in ws:
            for k in keys:
                use[k] = use.get(k, 0) + 1
        made, kcs = set(), []
        for name, wid, keys, nowname in ws:
            for k in keys:
                if k in made:
                    continue        # shared, already created: reused
                if k[0] not in self.templates or k[1] >= len(self.templates[k[0]]):
                    raise SystemExit("unknown kcontrol template %s[%d] of %r" % (k[0], k[1], name))
                tname = self.templates[k[0]][k[1]]
                if use[k] > 1:
                    cname = tname                     # shared: the template's name
                elif wid in ("mux", "demux"):
                    cname = tname if nowname else name
                elif wid in ("switch", "mixer", "pga", "effect", "out_drv"):
                    cname = tname if nowname else name + " " + tname
                elif wid == "mixer_named_ctl":
                    cname = tname
                else:
                    raise SystemExit("widget %r type %r with kcontrols" % (name, wid))
                made.add(k)
                kcs.append(cname)
        return [w[0] for w in ws], kcs

    def streams(self, key, arr):
        body = expand(array(self.text[key], arr), self.macros)
        return [strval(m.group(1)) for m in
                re.finditer(r"\.stream_name\s*=\s*((?:\"(?:[^\"\\]|\\.)*\"\s*)+)", body)]

    def routes(self, key, arr):
        out = []
        for e in self.elements(key, arr):
            inner = split_top(e.strip()[1:-1])
            out.append([None if x.strip() == "NULL" else strval(x) for x in inner])
        return out


def main(root, kcontrols_log=None):
    T = Tables(root)
    codec, star, abox, extcon = (T.text[k] for k in ("cs47l92.c", "star-a5.c", "abox-a5.c",
                                                      "extcon-madera.c"))
    P = "ABOX "
    c_ctl = set(T.controls("cs47l92.c", "cs47l92_snd_controls"))
    c_w, c_kc = T.widgets("cs47l92.c", "cs47l92_dapm_widgets")
    c_streams = T.streams("cs47l92.c", "cs47l92_dai")
    star_extra = set(T.controls("star-a5.c", "a5_codec_controls"))
    card_ctl = set(T.controls("star-a5.c", "a5_card_controls")) | \
        set(T.controls("star-a5.c", "a5_imp_controls"))
    card_w, card_kc = T.widgets("star-a5.c", "a5_widgets")
    ab_ctl = set(T.controls("abox-a5.c", "a5_controls")) | set(T.controls("abox-a5.c", "a5_if_controls"))
    ab_w, ab_kc = T.widgets("abox-a5.c", "a5_widgets")
    ab_streams = T.streams("abox-a5.c", "a5_dais")
    fw = set()
    for comp in T.elements("abox-a5.c", "a5_fw_pre"):
        f = split_top(comp.strip()[1:-1])
        for c in T.elements("abox-a5.c", f[2].strip()):
            fw.add(P + strval(f[1]) + " " + strval(split_top(c.strip()[1:-1])[1]))
    aliases = {}
    for e in T.elements("star-a5.c", "a5_inmux_aliases"):
        f = [x.strip() for x in split_top(e.strip()[1:-1])]
        aliases[strval(f[0])] = (strval(f[1]), None if f[2] == "NULL" else strval(f[2]))

    widgets_all = set(c_w) | set(c_streams) | set(card_w) | {P + w for w in ab_w} | \
        {P + s for s in ab_streams}
    ctl_late_probe = c_ctl | star_extra | card_ctl | {P + c for c in ab_ctl}
    ctl_dapm = set(c_kc) | set(card_kc) | {P + k for k in ab_kc}
    fails = []

    def fail(msg):
        fails.append(msg)
        print("FAIL " + msg)

    dup = sorted(n for n in set(c_kc) if c_kc.count(n) > 1)
    if dup:
        fail("cs47l92 DAPM kcontrol names created twice: %s" % dup)

    wraps = []
    for e in T.elements("star-a5.c", "a5_wraps"):
        f = fields(e)
        wraps.append((strval(f["name"]), f["rule"], f.get("dapm", "false") == "true"))
    nv = nn = 0
    for n, rule, dapm in wraps:
        if rule == "RULE_VOL":
            nv += 1
            if n not in c_ctl:
                fail("W1 capped volume %r is not a cs47l92 component control" % n)
            if dapm or n in ctl_dapm:
                fail("W1 capped volume %r is (marked as) a DAPM kcontrol" % n)
        else:
            nn += 1
            if n not in c_kc:
                fail("W2 gate %r is not a cs47l92 DAPM kcontrol" % n)
            if not dapm:
                fail("W2 gate %r not marked .dapm (looked up before the widgets exist)" % n)
    print("W  a5_wraps: %d capped volumes (component controls), %d gate controls (DAPM)" % (nv, nn))

    nr = na = 0
    for (sink, ctl, src) in T.routes("star-a5.c", "a5_routes"):
        nr += 1
        for w in (sink, src):
            if w not in widgets_all:
                fail("R card route %r -> %r: widget %r missing" % (src, sink, w))
    for (sink, ctl, src) in T.routes("abox-a5.c", "a5_routes"):
        na += 1
        for w in (sink, src):
            if P + w not in widgets_all:
                fail("R ABOX route %r -> %r: widget %r missing" % (src, sink, w))
    print("R  %d card routes, %d ABOX routes: every widget exists" % (nr, na))

    pins = re.findall(r'SOC_DAPM_PIN_SWITCH\("([^"]+)"\)', array(star, "a5_card_controls"))
    for pn in pins:
        if pn not in card_w:
            fail("P pin switch %r: no card widget" % pn)
    print("P  %d pin switches: card widgets" % len(pins))

    edges = {(src, sink) for sink, ctl, src in
             T.routes("cs47l92.c", "cs47l92_dapm_routes") + T.routes("star-a5.c", "a5_routes")}
    dai_link = {("AIF1 Capture", "ABOX UAIF0 Capture")}   # star-a5: UAIF0 <-> AIF1
    cw = hops = 0
    for e in T.elements("star-a5.c", "a5_capture"):
        f = split_top(e.strip()[1:-1])
        name, bias = strval(f[0]), strval(f[1])
        chain = [strval(x) for x in split_top(f[2].strip()[1:-1]) if x.strip() != "NULL"]
        for w in [bias] + chain:
            cw += 1
            if w not in widgets_all:
                fail("C %s: widget %r missing" % (name, w))
        if (bias, chain[0]) not in edges:
            fail("C %s: no route %r -> %r (bias)" % (name, bias, chain[0]))
        for a, b in zip(chain, chain[1:]):
            hops += 1
            if (a, b) not in edges and (a, b) not in dai_link:
                fail("C %s: no route %r -> %r" % (name, a, b))
    print("C  capture paths: %d widgets exist, %d hops are routes (or the UAIF0-AIF1 link)" %
          (cw, hops))

    for alias, (mux, mode) in sorted(aliases.items()):
        for t in (mux, mode):
            if t is not None and t not in c_kc:
                fail("A alias %r: target %r is not a cs47l92 DAPM kcontrol" % (alias, t))
        if alias in ctl_late_probe | ctl_dapm:
            fail("A alias %r collides with an existing control" % alias)
    print("A  aliases %s" % "; ".join("%s -> %s%s" % (a, m, " + " + d if d else "")
                                      for a, (m, d) in sorted(aliases.items())))

    fn = re.search(r"madera_extcon_get_micbias_src\([^)]*\)\s*\{", extcon)
    body = extcon[fn.end() - 1:balanced(extcon, fn.end() - 1)]
    pins_e = sorted(set(re.findall(r'return\s+"([^"]+)"', body)))
    for pn in pins_e:
        if pn not in c_w:
            fail("E extcon pin %r missing in cs47l92" % pn)
    print("E  extcon pins %s: cs47l92 widgets" % ", ".join(pins_e))

    hal = [strval(x) for x in split_top(array(star, "a5_hal_ctls"))]
    amp = {strval(x) for x in split_top(array(star, "a5_amp_ctls"))}
    known = ctl_late_probe | ctl_dapm | fw | set(aliases)
    missing = {h for h in hal if h not in known}
    if missing != amp:
        fail("H HAL names unresolved %s, expected exactly %s" % (sorted(missing), sorted(amp)))
    print("H  %d HAL names: %d resolve (%d DAPM kcontrols, %d aliases), missing = the %d "
          "a5_amp_ctls" % (len(hal), len(hal) - len(missing),
                           sum(1 for h in hal if h in ctl_dapm), sum(1 for h in hal if h in aliases),
                           len(amp)))
    shared = sorted(n for n in c_kc if n not in c_w)
    print("tables: cs47l92 %d controls, %d widgets, %d DAPM kcontrols (named by template, i.e. "
          "shared or named_ctl: %s), %d DAI streams; ABOX %d controls, %d widgets, %d DAPM "
          "kcontrols, %d streams; %d firmware placeholders; %d kcontrol templates" %
          (len(c_ctl), len(c_w), len(c_kc), ", ".join(shared), len(c_streams), len(ab_ctl),
           len(ab_w), len(ab_kc), len(ab_streams), len(fw), len(T.templates)))

    if kcontrols_log:
        expected = ctl_late_probe | ctl_dapm | fw | set(aliases)
        got = set()
        for line in open(kcontrols_log, errors="replace"):
            m = re.search(r"audio selftest A5: kcontrols: (.*)$", line.rstrip())
            if m and not re.match(r"\d+ total$", m.group(1)):
                got |= {x.strip() for x in m.group(1).split(" | ") if x.strip()}
        print("K  %d names in the log, %d expected; expected but absent %d: %s" %
              (len(got), len(expected), len(expected - got), sorted(expected - got)[:40]))
        print("K  present but not expected %d: %s" % (len(got - expected), sorted(got - expected)[:40]))

    print("PASS" if not fails else "FAIL (%d)" % len(fails))
    return 1 if fails else 0


MUTATIONS = [
    # audio-a6 r1 hardware failure: the gate looked up before the widgets exist
    ("gate-not-dapm", "star-a5.c", "{ .name = n, .rule = RULE_NONE_ONLY, .dapm = true }",
     "{ .name = n, .rule = RULE_NONE_ONLY }"),
    # Sol A6 R3-S1: a mode control name invented from the widget
    ("alias-mode-from-widget", "star-a5.c", '"IN1L Analog Mux", "IN1 Mode"',
     '"IN1L Analog Mux", "IN1L Mode"'),
    ("alias-mode2-from-widget", "star-a5.c", '"IN2L Analog Mux", "IN2 Mode"',
     '"IN2L Analog Mux", "IN2L Mode"'),
    # the sharing rule itself: IN1L/IN1R Mode no longer share a template ->
    # "IN1 Mode" stops existing (the aliases must then fail)
    ("unshare-in1-mode", "cs47l92.c", 'SND_SOC_DAPM_MUX("IN1R Mode", SND_SOC_NOPM, 0, 0, &madera_inmode[0])',
     'SND_SOC_DAPM_MUX("IN1R Mode", SND_SOC_NOPM, 0, 0, &madera_inmode[2])'),
    # an unshared mux named after its template instead of its widget
    ("alias-mux-template", "star-a5.c", '{ "IN2R Mux", "IN2R Analog Mux"', '{ "IN2R Mux", "IN2R Mux"'),
    ("capped-name", "star-a5.c", 'WRAP_VOL("HPOUT2 Digital Volume"', 'WRAP_VOL("HPOUT2 Digital Volume X"'),
    ("gate-name", "star-a5.c", 'WRAP_MIX("HPOUT1L")', 'WRAP_MIX("HPOUT1")'),
    ("capture-pga", "star-a5.c", '"IN1L Mode",\n\t\t\t\t\t"IN1L",', '"IN1L Mode",\n\t\t\t\t\t"IN1L PGA",'),
    ("capture-hop", "star-a5.c", '{ "DMIC1", "IN3L",', '{ "DMIC1", "IN3R",'),
    ("hal-name", "star-a5.c", '"HPOUT2L Input 1",', '"HPOUT2L Input 1x",'),
    ("route-widget", "star-a5.c", '{ "HEADSETMIC", NULL, "MICBIAS2A" }',
     '{ "HEADSETMIC", NULL, "MICBIAS3A" }'),
]


if __name__ == "__main__":
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    root = args[0] if args else "."
    if "--kcontrols" in sys.argv:
        log = sys.argv[sys.argv.index("--kcontrols") + 1]
        args = [a for a in args if a != log]
        root = args[0] if args else "."
        sys.exit(main(root, log))
    if "--mutations" not in sys.argv:
        sys.exit(main(root))
    import contextlib
    import io
    caught = 0
    for name, key, old, new in MUTATIONS:
        MUTATE = (key, old, new)
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = main(root)
        first = next((l for l in buf.getvalue().splitlines() if l.startswith("FAIL")), "")
        print("mutation %-24s %s  %s" % (name, "caught" if rc else "MISSED", first[:100]))
        caught += 1 if rc else 0
    MUTATE = None
    print("mutations: %d of %d caught" % (caught, len(MUTATIONS)))
    sys.exit(0 if caught == len(MUTATIONS) else 1)
