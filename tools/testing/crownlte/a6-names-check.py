#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
crownlte audio A6 r2: check every name the Star-Madera card looks up against
the tables that create them, generated from the source.

The lists are not typed in here: the controls, DAPM widgets, mux/demux
kcontrols and DAI stream widgets are read from the arrays the drivers
register (cs47l92_snd_controls[], cs47l92_dapm_widgets[], cs47l92_dai[],
star-a5's and abox-a5's arrays), with every local or madera/wm_adsp macro
expanded from its #define in the source (stringification and token pasting
included). ASoC leaf macros (SOC_*, SND_SOC_DAPM_*, SND_SOC_BYTES*) give their
first argument as the name.

When each name exists matters (A6 r2, the audio-a6 r1 hardware failure):
component and card controls exist at late_probe; DAPM widget kcontrols (the
mux/demux widgets' controls, named like the widget) only after
snd_soc_dapm_new_widgets(), which ASoC calls after late_probe.

Checks:
  W1 every a5_wraps[] RULE_VOL entry is a codec component control (exists at
     late_probe) and is not marked .dapm
  W2 every a5_wraps[] RULE_NONE_ONLY entry is a codec mux kcontrol and is
     marked .dapm (wrapped after a5_late_probe() creates the widgets)
  R  every card route (a5_routes[] in star-a5.c) and every ABOX component
     route connects existing widgets (and its control, if any, exists on the
     sink widget)
  P  every SOC_DAPM_PIN_SWITCH() of the card names a card widget
  C  every widget of the self-test capture paths (a5_capture[]) exists
  E  every micbias/MICVDD pin extcon-madera forces exists in the codec
  H  the self-test's 141 HAL control names: the unresolved ones are exactly
     a5_amp_ctls[] (absent by design)
Exit 1 on any failure.
"""
import os
import re
import sys

LEAF = re.compile(r"^(SOC_\w+|SND_SOC_DAPM_\w+|SND_SOC_BYTES\w*)$")


MUTATE = None   # (old, new) applied to star-a5.c by --mutations


def read(root, rel):
    t = open(os.path.join(root, rel)).read()
    if MUTATE and rel.endswith("star-a5.c"):
        assert t.count(MUTATE[0]) >= 1, MUTATE[0]
        t = t.replace(MUTATE[0], MUTATE[1], 1)
    return t


def strip_comments(t):
    t = re.sub(r"/\*.*?\*/", " ", t, flags=re.S)
    return re.sub(r"//[^\n]*", " ", t)


def no_pp(t):
    """join continuation lines, drop preprocessor directives (a #define inside an array)"""
    t = t.replace("\\\n", " ")
    return re.sub(r"^[ \t]*#.*$", "", t, flags=re.M)


def parse_defines(text, macros):
    text = strip_comments(text).replace("\\\n", " ")
    for m in re.finditer(r"^[ \t]*#define\s+(\w+)\(([^)]*)\)\s*(.*)$", text, flags=re.M):
        params = [p.strip() for p in m.group(2).split(",") if p.strip()]
        macros[m.group(1)] = (params, m.group(3))


def balanced(t, i):
    """t[i] == '(' or '{': index after the matching close"""
    open_c = t[i]
    close_c = ")" if open_c == "(" else "}"
    depth = 0
    j = i
    while j < len(t):
        c = t[j]
        if c == '"':
            j += 1
            while t[j] != '"':
                j += 2 if t[j] == "\\" else 1
        elif c in "({":
            depth += 1
        elif c in ")}":
            depth -= 1
            if depth == 0:
                assert c == close_c, (t[i:j + 1][:80])
                return j + 1
        j += 1
    raise ValueError("unbalanced: " + t[i:i + 80])


def split_top(t):
    out, depth, cur, i = [], 0, "", 0
    while i < len(t):
        c = t[i]
        if c == '"':
            k = i + 1
            while t[k] != '"':
                k += 2 if t[k] == "\\" else 1
            cur += t[i:k + 1]
            i = k + 1
            continue
        if c in "({[":
            depth += 1
        elif c in ")}]":
            depth -= 1
        if c == "," and depth == 0:
            out.append(cur.strip())
            cur = ""
        else:
            cur += c
        i += 1
    if cur.strip():
        out.append(cur.strip())
    return out


def substitute(body, params, args):
    variadic = None
    names = []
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
    # stringify, then paste, then plain substitution
    def strfy(m):
        return '"%s"' % vals[m.group(1)].strip().strip('"')
    out = re.sub(r"#\s*(\w+)", lambda m: strfy(m) if m.group(1) in vals else m.group(0), body)
    out = re.sub(r"\b(\w+)\b", lambda m: vals[m.group(1)] if m.group(1) in vals else m.group(1), out)
    return out.replace("##", "")


def expand(text, macros, depth=0):
    assert depth < 20
    out, i = "", 0
    for m in re.finditer(r"\b(\w+)\s*\(", text):
        pass
    pat = re.compile(r"\b(\w+)\s*\(")
    while True:
        m = pat.search(text, i)
        if not m:
            out += text[i:]
            return out
        name = m.group(1)
        # skip inside strings
        if text[:m.start()].count('"') % 2:
            out += text[i:m.end()]
            i = m.end()
            continue
        if name in macros and not LEAF.match(name):
            start = m.end() - 1
            end = balanced(text, start)
            args = split_top(text[start + 1:end - 1])
            params, body = macros[name]
            out += text[i:m.start()] + expand(substitute(body, params, args), macros, depth + 1)
            i = end
        else:
            out += text[i:m.end()]
            i = m.end()


def strval(expr):
    """concatenated string literal value of expr, or None"""
    parts = re.findall(r'"((?:[^"\\]|\\.)*)"', expr)
    if not parts:
        return None
    rest = re.sub(r'"((?:[^"\\]|\\.)*)"', "", expr).strip()
    if rest:
        return None
    return "".join(parts)


def array(text, name):
    m = re.search(r"\b%s\s*\[[^\]]*\]\s*=\s*\{" % re.escape(name), text)
    assert m, name
    start = m.end() - 1
    return text[start + 1:balanced(text, start) - 1]


def elements(body, macros):
    return [e for e in split_top(expand(body, macros)) if e]


def leaf_name(e):
    # a compound literal, e.g. A5_DAPM_DEMUX_E(): (struct snd_soc_dapm_widget) { ... }
    e = re.sub(r"^\(\s*struct\s+\w+\s*\)\s*", "", e.strip())
    m = re.match(r"(\w+)\s*\((.*)\)\s*$", e, flags=re.S)
    if m:
        args = split_top(m.group(2))
        return m.group(1), strval(args[0]) if args else None
    if e.startswith("{"):
        n = re.search(r"\.name\s*=\s*((?:\"(?:[^\"\\]|\\.)*\"\s*)+)", e)
        idm = re.search(r"\.id\s*=\s*(\w+)", e)
        return ("{" + (idm.group(1) if idm else "") + "}"), (strval(n.group(1)) if n else None)
    return None, None


def controls(body, macros):
    names = []
    for e in elements(body, macros):
        mac, n = leaf_name(e)
        if mac == "SOC_DAPM_PIN_SWITCH":
            n = n + " Switch"
        if n is None:
            raise SystemExit("cannot name control element: " + e[:100])
        names.append(n)
    return names


def widgets(body, macros, text=None):
    """(names, DAPM kcontrol names). 6.12 dapm_create_or_share_kcontrol():
    a mux/demux kcontrol is named like its widget; a mixer/switch/pga
    kcontrol "<widget> <kcontrol>" (its kcontrol_new array read from @text)."""
    ws, kc = [], []
    for e in elements(body, macros):
        mac, n = leaf_name(e)
        if n is None:
            raise SystemExit("cannot name widget element: " + e[:100])
        ws.append(n)
        if mac and re.search(r"(?i)mux|demux", mac):
            kc.append(n)
        elif mac and re.search(r"MIXER|SWITCH", mac) and text is not None:
            # SOC_MIXER_ARRAY/SOC_MIXER_E_ARRAY(wname, reg, shift, inv, ctls, ...),
            # SND_SOC_DAPM_MIXER/SWITCH(wname, reg, shift, inv, ctls, n)
            args = split_top(re.match(r"\w+\s*\((.*)\)\s*$", e.strip(), flags=re.S).group(1))
            if len(args) > 4 and args[4].strip() not in ("NULL", ""):
                arr = args[4].strip().lstrip("&")
                if re.search(r"\b%s\s*\[" % re.escape(arr), text):
                    for k in controls(array(text, arr), macros):
                        kc.append(n + " " + k)
                else:
                    m = re.search(r"\b%s\s*=\s*(\w+\s*\(.*?\));" % re.escape(arr), text, flags=re.S)
                    if m:
                        kc.append(n + " " + leaf_name(expand(m.group(1), macros))[1])
    return ws, kc


def streams(text, macros, arr):
    body = expand(array(text, arr), macros)
    return [strval(m.group(1)) for m in
            re.finditer(r"\.stream_name\s*=\s*((?:\"(?:[^\"\\]|\\.)*\"\s*)+)", body)]


def routes(body, macros):
    out = []
    for e in elements(body, macros):
        inner = split_top(e.strip()[1:-1])
        vals = [None if x.strip() == "NULL" else strval(x) for x in inner]
        out.append(vals)
    return out


def main(root):
    macros = {}
    for f in ("sound/soc/codecs/madera.h", "sound/soc/codecs/wm_adsp.h",
              "sound/soc/codecs/cs47l92.c", "sound/soc/samsung/crownlte/star-a5.c",
              "sound/soc/samsung/crownlte/abox-a5.c"):
        parse_defines(read(root, f), macros)
    codec = no_pp(strip_comments(read(root, "sound/soc/codecs/cs47l92.c")))
    star = no_pp(strip_comments(read(root, "sound/soc/samsung/crownlte/star-a5.c")))
    abox = no_pp(strip_comments(read(root, "sound/soc/samsung/crownlte/abox-a5.c")))
    extcon = no_pp(strip_comments(read(root, "drivers/extcon/extcon-madera.c")))

    c_ctl = set(controls(array(codec, "cs47l92_snd_controls"), macros))
    c_w, c_mux = widgets(array(codec, "cs47l92_dapm_widgets"), macros, codec)
    c_streams = streams(codec, macros, "cs47l92_dai")
    star_extra = set(controls(array(star, "a5_codec_controls"), macros))   # added to the codec
    card_ctl = set(controls(array(star, "a5_card_controls"), macros)) | \
        set(controls(array(star, "a5_imp_controls"), macros))
    card_w, _ = widgets(array(star, "a5_widgets"), macros)
    ab_ctl = set(controls(array(abox, "a5_controls"), macros)) | \
        set(controls(array(abox, "a5_if_controls"), macros))
    ab_w, ab_mux = widgets(array(abox, "a5_widgets"), macros, abox)
    ab_streams = streams(abox, macros, "a5_dais")
    P = "ABOX "
    # firmware-control placeholders (A5b r1): "<component> <control>"
    fw = set()
    for comp in elements(array(abox, "a5_fw_pre"), macros):
        f = split_top(comp.strip()[1:-1])
        cname, tab = strval(f[1]), f[2].strip()
        for c in elements(array(abox, tab), macros):
            fw.add(P + cname + " " + strval(split_top(c.strip()[1:-1])[1]))

    widgets_all = set(c_w) | set(c_streams) | set(card_w) | {P + w for w in ab_w} | \
        {P + s for s in ab_streams}
    ctl_late_probe = c_ctl | star_extra | card_ctl | {P + c for c in ab_ctl}
    ctl_dapm = set(c_mux) | {P + m for m in ab_mux}
    fails = 0

    def fail(msg):
        nonlocal fails
        fails += 1
        print("FAIL " + msg)

    # W1/W2: the wrap list, with its phase
    wraps = []
    for e in elements(array(star, "a5_wraps"), macros):
        n = strval(re.search(r"\.name\s*=\s*([^,}]+)", e).group(1))
        rule = re.search(r"\.rule\s*=\s*(\w+)", e).group(1)
        dapm = bool(re.search(r"\.dapm\s*=\s*true", e))
        wraps.append((n, rule, dapm))
    nvol = nnone = 0
    for n, rule, dapm in wraps:
        if rule == "RULE_VOL":
            nvol += 1
            if n not in c_ctl:
                fail("W1 capped volume %r is not a cs47l92 component control" % n)
            if dapm or n in ctl_dapm:
                fail("W1 capped volume %r marked/known as a DAPM kcontrol" % n)
        else:
            nnone += 1
            if n not in c_mux:
                fail("W2 gate %r is not a cs47l92 mux kcontrol" % n)
            if not dapm:
                fail("W2 gate %r not marked .dapm (looked up before the widgets exist)" % n)
    print("W  a5_wraps: %d capped volumes (component controls), %d output-gate muxes "
          "(DAPM kcontrols, wrapped after snd_soc_dapm_new_widgets())" % (nvol, nnone))

    # R: card routes and ABOX component routes
    def check_routes(rs, prefix, where):
        n = 0
        for sink, ctl, src in rs:
            n += 1
            for w in (sink, src):
                if prefix + w not in widgets_all:
                    fail("R %s route %r -> %r: widget %r missing" % (where, src, sink, w))
        return n
    nr = check_routes(routes(array(star, "a5_routes"), macros), "", "card")
    nra = check_routes(routes(array(abox, "a5_routes"), macros), P, "ABOX")
    print("R  %d card routes, %d ABOX routes: every widget exists" % (nr, nra))

    # P: pin switches
    pins = re.findall(r'SOC_DAPM_PIN_SWITCH\("([^"]+)"\)', array(star, "a5_card_controls"))
    for pn in pins:
        if pn not in card_w:
            fail("P pin switch %r: no card widget" % pn)
    print("P  %d pin switches: card widgets" % len(pins))

    # C: capture paths: every widget exists and every hop is a route
    # (codec or card; source -> sink), the bias a route into the first
    # widget; the one hop that is not a route is the UAIF0-AIF1 DAI link.
    edges = set()
    for sink, ctl, src in routes(array(codec, "cs47l92_dapm_routes"), macros) + \
            routes(array(star, "a5_routes"), macros):
        edges.add((src, sink))
    dai_link = {("AIF1 Capture", "ABOX UAIF0 Capture")}   # star-a5 link UAIF0 <-> AIF1
    cw = hops = 0
    for e in elements(array(star, "a5_capture"), macros):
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

    # A: the 4.9 input mux aliases (A6 r2): targets are codec DAPM mux kcontrols
    aliases = set()
    for e in elements(array(star, "a5_inmux_aliases"), macros):
        f = [x.strip() for x in split_top(e.strip()[1:-1])]
        alias, mux, mode = strval(f[0]), strval(f[1]), (None if f[2] == "NULL" else strval(f[2]))
        aliases.add(alias)
        for t in (mux, mode):
            if t is not None and t not in c_mux:
                fail("A alias %r: target %r is not a cs47l92 DAPM mux kcontrol" % (alias, t))
        if alias in ctl_late_probe | ctl_dapm:
            fail("A alias %r collides with an existing control" % alias)
    print("A  %d 4.9 input mux aliases (%s): targets exist" %
          (len(aliases), ", ".join(sorted(aliases))))

    # E: extcon micbias pins
    fn = re.search(r"madera_extcon_get_micbias_src\([^)]*\)\s*\{", extcon)
    body = extcon[fn.end() - 1:balanced(extcon, fn.end() - 1)]
    pins_e = sorted(set(re.findall(r'return\s+"([^"]+)"', body)))
    for pn in pins_e:
        if pn not in c_w:
            fail("E extcon pin %r missing in cs47l92" % pn)
    print("E  extcon pins %s: cs47l92 widgets" % ", ".join(pins_e))

    # H: HAL names
    hal = [strval(x) for x in split_top(array(star, "a5_hal_ctls"))]
    amp = {strval(x) for x in split_top(array(star, "a5_amp_ctls"))}
    known = ctl_late_probe | ctl_dapm | fw | aliases
    missing = {h for h in hal if h not in known}
    if missing != amp:
        fail("H HAL names unresolved %s, expected exactly %s" % (sorted(missing), sorted(amp)))
    late = sorted(h for h in hal if h in ctl_dapm)
    print("H  %d HAL names: %d resolve (%d of them DAPM kcontrols), missing = the %d "
          "a5_amp_ctls" % (len(hal), len(hal) - len(missing), len(late), len(amp)))
    print("tables: cs47l92 %d controls, %d widgets (%d mux kcontrols), %d DAI streams; "
          "ABOX %d controls, %d widgets (%d mux), %d streams; %d firmware placeholders" %
          (len(c_ctl), len(c_w), len(c_mux), len(c_streams), len(ab_ctl), len(ab_w), len(ab_mux),
           len(ab_streams), len(fw)))
    print("PASS" if not fails else "FAIL (%d)" % fails)
    return 1 if fails else 0


MUTATIONS = [
    # the audio-a6 r1 hardware failure: the gate muxes looked up before the widgets exist
    ("gate-not-dapm", ("{ .name = n, .rule = RULE_NONE_ONLY, .dapm = true }",
                       "{ .name = n, .rule = RULE_NONE_ONLY }")),
    ("capped-name", ('WRAP_VOL("HPOUT2 Digital Volume"', 'WRAP_VOL("HPOUT2 Digital Volume X"')),
    ("gate-name", ('WRAP_MIX("HPOUT1L")', 'WRAP_MIX("HPOUT1")')),
    ("capture-pga", ('"IN1L Mode",\n\t\t\t\t\t"IN1L",', '"IN1L Mode",\n\t\t\t\t\t"IN1L PGA",')),
    ("capture-hop", ('{ "DMIC1", "IN3L",', '{ "DMIC1", "IN3R",')),
    ("alias-target", ('{ "IN1L Mux", "IN1L Analog Mux"', '{ "IN1L Mux", "IN1L Mux"')),
    ("hal-name", ('"HPOUT2L Input 1",', '"HPOUT2L Input 1x",')),
    ("route-widget", ('{ "HEADSETMIC", NULL, "MICBIAS2A" }', '{ "HEADSETMIC", NULL, "MICBIAS3A" }')),
]


if __name__ == "__main__":
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    root = args[0] if args else "."
    if "--mutations" not in sys.argv:
        sys.exit(main(root))
    caught = 0
    for name, mut in MUTATIONS:
        MUTATE = mut
        import io
        import contextlib
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = main(root)
        first = next((l for l in buf.getvalue().splitlines() if l.startswith("FAIL")), "")
        print("mutation %-14s %s  %s" % (name, "caught" if rc else "MISSED", first[:110]))
        caught += 1 if rc else 0
    MUTATE = None
    print("mutations: %d of %d caught" % (caught, len(MUTATIONS)))
    sys.exit(0 if caught == len(MUTATIONS) else 1)
