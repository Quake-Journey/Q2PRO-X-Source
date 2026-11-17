#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""HARD release gate (TZ 2.1 / 11.3 + Codex P0 audit 2026-08-23): the AVFX
cvar-info registry is complete and truthful.

Until 2026-08-23 this script was advisory for the thing that actually broke:
missing metadata was printed as `out of delta scope`, and 58 validly registered
Surface-Covering names were reported as STALE (their names are composed at
runtime from a prefix table, so no literal `Cvar_Get` scan sees them), which
made the script exit before it ever printed the advisory inventory.  A public
cvar (`cl_avfx_water_realistic`) therefore shipped in the guided menu with no
Cvar Browser row and no inline console description.

This version is a gate.  It fails the build when:

  * an AVFX cvar-info entry describes a cvar that is not registered (stale),
  * a guided-menu AVFX widget is bound to a cvar with no cvar-info entry,
  * a guided-menu AVFX widget is bound to a cvar that is not registered at all,
  * any PUBLIC AVFX cvar (preset-schema owned or literally registered) has no
    cvar-info entry and is not on the exact-name internal allowlist,
  * an allowlist entry is documented anyway, is not registered, or does not
    carry owner / default / consumer / reason,
  * any AVFX entry has an empty, placeholder or non-Russian RU field, an empty
    EN field, or no value/range hint,
  * two entries share a name, or the merged tables outgrow the shared cvar
    browser capacity, or a table stops being reachable from the browser or the
    console dispatcher.

REGISTRATION AUTHORITY (why there are no false "stale" reports any more):

  1. `tools/data/avfx_preset_schema.txt` — captured from the running client by
     `cl_avfx_preset_schema_dump`, i.e. measured runtime truth for every
     writer-owned AVFX cvar however it was registered.
  2. every literal `Cvar_Get("name", ...)` in `src/`.
  3. the two families whose names are COMPOSED at runtime, resolved here from
     their own source tables so a source change moves the guard with it:
       - Surface Coverings: `s_prefix[]` x every `cov_get_(i, "_suffix", ...)`
         call site in `src/client/avfx_surface_coverings.c`;
       - Volumetric-cloud layers: `cl_avfx_volclouds_l%d_` for 1..VC_LAYERS x
         every `VC_LREG_F/I(arr, "suffix", ...)` call site in
         `src/client/avfx.c`.
     Each resolver asserts it produced a non-empty family, so a refactor that
     breaks the resolution fails loudly instead of silently degrading into a
     wall of "stale" reports.

Exit 0 = GREEN.  Prints the full machine-readable inventory (registered,
documented, public-missing, explicit-internal, stale) and writes it to
`tools/data/avfx_cvar_info_inventory.json`.
"""
import re, sys, io, os, json

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(REPO, "src")
INFO = ["src/client/q2prox_cvar_info_q2prox.c", "src/client/q2prox_cvar_info_q2pro.c"]
MENUS = ["src/client/ui/q2pro-x.menu2", "src/client/ui/q2pro-x-mp.menu2"]
MANIFEST = os.path.join(REPO, "tools", "data", "avfx_preset_schema.txt")
ALLOWLIST = os.path.join(REPO, "tools", "data", "avfx_cvar_info_internal_allowlist.json")
INVENTORY = os.path.join(REPO, "tools", "data", "avfx_cvar_info_inventory.json")
BROWSER = os.path.join(REPO, "src", "client", "cvar_browser.c")
DISPATCH = os.path.join(REPO, "src", "client", "q2prox_cvar_info.c")

err = []


def fail(msg):
    err.append(msg)


def read(rel):
    return io.open(os.path.join(REPO, rel), encoding="utf-8", errors="replace").read()


def avfx(n):
    return (n == "cl_avfx"
            or n.startswith(("cl_avfx_", "cl_avfxgen_", "cl_sp_avfx_",
                             "cl_sp_monster_avfx_")))


# ---------------------------------------------------------------------------
# 1. registration authority
# ---------------------------------------------------------------------------
manifest = set()
for ln in io.open(MANIFEST, encoding="utf-8"):
    if ln.startswith("#") or not ln.strip():
        continue
    manifest.add(ln.rstrip("\n").split("\t")[0])
if len(manifest) < 1000:
    fail("preset-schema manifest looks truncated: %d names" % len(manifest))

literal = set()
for root, _d, fns in os.walk(SRC):
    for fn in fns:
        if fn.endswith((".c", ".h")):
            txt = io.open(os.path.join(root, fn), encoding="utf-8",
                          errors="replace").read()
            literal.update(re.findall(r'Cvar_Get\(\s*"([a-z_0-9]+)"', txt))


def resolve_coverings():
    """prefix table x cov_get_ suffixes (src/client/avfx_surface_coverings.c)."""
    txt = read("src/client/avfx_surface_coverings.c")
    m = re.search(r's_prefix\[[A-Z_0-9]*\]\s*=\s*\{(.*?)\};', txt, re.S)
    if not m:
        fail("coverings resolver: s_prefix[] table not found — resolver is stale")
        return set()
    prefixes = re.findall(r'"([a-z_0-9]+)"', m.group(1))
    suffixes = re.findall(r'cov_get_\(\s*[A-Za-z_0-9]+\s*,\s*"([a-z_0-9]*)"', txt)
    if not prefixes or not suffixes:
        fail("coverings resolver: prefixes=%d suffixes=%d" % (len(prefixes), len(suffixes)))
        return set()
    return set(p + s for p in prefixes for s in suffixes)


def resolve_volcloud_layers():
    """cl_avfx_volclouds_l%d_ x VC_LREG_* suffixes (src/client/avfx.c)."""
    txt = read("src/client/avfx.c")
    m = re.search(r'#define\s+VC_LAYERS\s+(\d+)', txt)
    fmt = re.search(r'"(cl_avfx_volclouds_l)%d_"\s*sfx', txt)
    if not m or not fmt:
        fail("volcloud layer resolver: VC_LAYERS / name format not found — resolver is stale")
        return set()
    layers = int(m.group(1))
    suffixes = re.findall(r'VC_LREG_[FI]\(\s*[a-z_0-9]+\s*,\s*"([a-z_0-9]+)"', txt)
    if layers <= 0 or not suffixes:
        fail("volcloud layer resolver: layers=%d suffixes=%d" % (layers, len(suffixes)))
        return set()
    return set("%s%d_%s" % (fmt.group(1), i + 1, s)
               for i in range(layers) for s in suffixes)


def resolve_custom_preset_names():
    """cl_avfx[_global][_music]_user_preset_name_%d (src/client/avfx.c).

    Registered through CL_AVFX_CustomPresetNameCvarScoped(), whose patterns and
    slot counts live in avfx.c / avfx.h.  These are per-user storage slots, not
    settings, so they are classified in the internal allowlist by exact name —
    which is only possible if the guard can enumerate them in the first place.
    """
    txt = read("src/client/avfx.c")
    hdr = read("src/client/avfx.h")
    m = re.search(r'CL_AVFX_CustomPresetNameCvarScoped\(.*?\n\}', txt, re.S)
    if not m:
        fail("custom-preset-name resolver: composer function not found — "
             "resolver is stale")
        return set()
    patterns = re.findall(r'"(cl_avfx[a-z_]*_user_preset_name_)%d"', m.group(0))
    regular = re.search(r'#define\s+AVFX_CUSTOM_PRESET_REGULAR_SLOTS\s+(\d+)', hdr)
    music = re.search(r'#define\s+AVFX_CUSTOM_PRESET_MUSIC_SLOTS\s+(\d+)', hdr)
    if len(patterns) != 4 or not regular or not music:
        fail("custom-preset-name resolver: patterns=%d slot counts=%s/%s — "
             "resolver is stale" % (len(patterns), bool(regular), bool(music)))
        return set()
    out = set()
    for p in patterns:
        n = int(music.group(1)) if "_music_" in p else int(regular.group(1))
        out.update("%s%d" % (p, i + 1) for i in range(n))
    return out


def resolve_contact_registry():
    """Every Player Contact Effects cvar, from the ONE descriptor registry.

    Q2PRO-X 1.6: these are registered by walking
    src/client/avfx_contact_preset_data.inc, so no Cvar_Get name literal
    exists to find.  The registry IS the authority; enumerating it here is
    what makes the coverage checks below able to see the family at all.
    """
    txt = read("src/client/avfx_contact_preset_data.inc")
    simple = re.findall(r'^Q2PX_CONTACT_CVAR\(\s*"([a-z_0-9]+)"', txt, re.M)
    weapons = re.findall(r'^Q2PX_CONTACT_WEAPON\(\s*([a-z0-9_]+)\s*,', txt, re.M)
    if not simple or not weapons:
        fail("contact registry resolver: simple=%d weapons=%d — resolver is "
             "stale" % (len(simple), len(weapons)))
        return set()
    out = set(simple)
    for wid in weapons:
        for sfx in ("enable", "live_blood", "corpse_blood", "decal",
                    "vaporize", "debris", "debris_size"):
            out.add("cl_avfx_contact_weapon_%s_%s" % (wid, sfx))
    # The two session-only diagnostics are registered too, and both carry
    # bilingual info; they are classified session-only elsewhere.
    out.add("cl_avfx_contact_debug")
    out.add("cl_avfx_contact_profile")
    return out


def resolve_particle_family_registry():
    """Every AVFX particle-family cvar, from the ONE generated family table.

    Q2PRO-X 1.6 SPRGB-1: the five controls of each family are registered by
    walking src/client/q2prox_particle_families.inc, so no Cvar_Get name
    literal exists to find.  The generated table IS the authority.
    """
    txt = read("src/client/q2prox_particle_families.inc")
    names = set(re.findall(r'"(cl_avfx_particle_[a-z_0-9]+)"', txt))
    if len(names) < 5:
        fail("particle family resolver: %d AVFX names — resolver is stale"
             % len(names))
    return names


contact_names = resolve_contact_registry()
particle_names = resolve_particle_family_registry()

composed = (resolve_coverings() | resolve_volcloud_layers()
            | resolve_custom_preset_names() | contact_names | particle_names)
registered = set(n for n in (manifest | literal | composed) if avfx(n))
# Every composed name that the preset writer OWNS must also be visible in the
# measured runtime manifest; if it is not, either the resolver or the captured
# manifest is stale.  The custom-preset NAME slots are deliberately excluded
# from the writer (they are the user's own slot labels), so they are registered
# but never in the schema — the resolver is what makes them visible here at all.
for n in sorted(composed):
    if "_user_preset_name_" in n:
        continue
    if n in contact_names:
        # Player Contact Effects is a DISJOINT preset domain (Q2PRO-X 1.6).
        # Its cvars have their own registry, schema dump and snapshot writer,
        # and the ordinary AVFX preset schema must never contain one of them.
        # That absence is asserted below instead of being tolerated here.
        continue
    if n not in manifest:
        fail("composed registration %s is absent from the captured runtime schema "
             "manifest (resolver or manifest is stale)" % n)

# The disjointness, asserted from this side too: not one contact cvar may
# appear in the ordinary AVFX preset schema manifest.
for n in sorted(contact_names):
    if n in manifest:
        fail("ordinary AVFX preset schema contains the Player Contact cvar %s — "
             "the two preset domains are disjoint" % n)

# ---------------------------------------------------------------------------
# 2. cvar-info tables
# ---------------------------------------------------------------------------
TOKEN = re.compile(r'"(?:[^"\\]|\\.)*"|NULL|\{|\}|,|[A-Za-z_][A-Za-z_0-9]*')


def expand_includes(rel, text):
    """Inline any sibling .inc the table pulls in.

    Q2PRO-X 1.6 splits generated blocks (Player Contact Effects) into a
    generated .inc so one authored table can drive the menu rows and the cvar
    info together.  The table is still ONE table; this guard must see all of
    it, or a generated block would silently escape every check below."""
    base = os.path.dirname(rel)

    def repl(m):
        inc = os.path.join(base, m.group(1))
        path = os.path.join(REPO, inc)
        if not os.path.exists(path):
            fail("%s includes %s, which does not exist" % (rel, m.group(1)))
            return ""
        return read(inc)

    return re.sub(r'^#include "([A-Za-z0-9_./-]+\.inc)"\s*$', repl, text,
                  flags=re.M)


def parse_table(rel):
    body = expand_includes(rel, read(rel)).split("[] = {", 1)[1]
    out, i = [], 0
    while True:
        m = re.search(r'\{\s*"([a-z_0-9]+)"\s*,', body[i:])
        if not m:
            return out
        start, depth, j = i + m.start(), 0, i + m.start()
        while j < len(body):
            if body[j] == '{':
                depth += 1
            elif body[j] == '}':
                depth -= 1
                if depth == 0:
                    break
            j += 1
        fields, cur, depth = [], [], 0
        for tok in TOKEN.findall(body[start:j + 1]):
            if tok == '{':
                depth += 1
                if depth == 1:
                    continue
            if tok == '}':
                depth -= 1
                if depth == 0:
                    break
            if tok == ',' and depth == 1:
                fields.append(cur)
                cur = []
                continue
            cur.append(tok)
        if cur:
            fields.append(cur)
        out.append((m.group(1), fields, rel))
        i = j + 1


def strval(toks):
    if not toks or "NULL" in toks:
        return None
    parts = [t[1:-1] for t in toks if t.startswith('"')]
    return "".join(parts) if parts else None


entries = []
for rel in INFO:
    got = parse_table(rel)
    if len(got) < 100:
        fail("%s parsed only %d entries — table parser is stale" % (rel, len(got)))
    entries += got

info = {}
for name, fields, rel in entries:
    if name in info:
        fail("duplicate cvar-info entry: %s (%s and %s)" % (name, info[name][1], rel))
    info[name] = (fields, rel)

PLACEHOLDER = re.compile(r'\b(tbd|todo|fixme|xxx|placeholder|описание|заполнить)\b', re.I)
CYRILLIC = re.compile(r'[Ѐ-ӿ]')

for name, (fields, rel) in sorted(info.items()):
    if not avfx(name):
        continue
    desc = strval(fields[1]) if len(fields) > 1 else None
    vals = strval(fields[2]) if len(fields) > 2 else None
    dru = strval(fields[4]) if len(fields) > 4 else None
    vru = strval(fields[5]) if len(fields) > 5 else None
    if not desc or len(desc.strip()) < 20:
        fail("%s: English description missing or too short to be real" % name)
    if not vals or not vals.strip():
        fail("%s: no English value/range hint" % name)
    if not dru or not dru.strip():
        fail("%s: no Russian description" % name)
    elif not CYRILLIC.search(dru):
        fail("%s: Russian description carries no Cyrillic text" % name)
    elif dru.strip() == (desc or "").strip():
        fail("%s: Russian description is a copy of the English one" % name)
    if not vru or not vru.strip():
        fail("%s: no Russian value/range hint" % name)
    for field, text in (("desc", desc), ("values", vals),
                        ("desc_ru", dru), ("values_ru", vru)):
        if text and PLACEHOLDER.search(text):
            fail("%s: %s contains placeholder wording (%r)" % (name, field, text[:60]))

# ---------------------------------------------------------------------------
# 3. guided-menu widgets (both the SP and the MP menu)
# ---------------------------------------------------------------------------
WIDGET = re.compile(r'^\s*(range|toggle|pairs|values|field)\b')
CVARLIKE = re.compile(r'\b(cl_avfx[a-z0-9_]*|cl_sp_avfx_[a-z0-9_]*'
                      r'|cl_sp_monster_avfx_[a-z0-9_]*)\b')
widgets = {}
for rel in MENUS:
    for ln in read(rel).split("\n"):
        if ln.lstrip().startswith("//") or not WIDGET.match(ln):
            continue
        m = CVARLIKE.search(re.sub(r'"(?:[^"\\]|\\.)*"', '', ln))
        if m:
            widgets.setdefault(m.group(1), set()).add(os.path.basename(rel))
if len(widgets) < 500:
    fail("menu widget scan found only %d AVFX widgets — scanner is stale" % len(widgets))

# ---------------------------------------------------------------------------
# 4. explicit internal allowlist (exact names only)
# ---------------------------------------------------------------------------
with io.open(ALLOWLIST, encoding="utf-8") as fh:
    allow_doc = json.load(fh)
allow = {}
for e in allow_doc.get("entries", []):
    n = e.get("name", "")
    if not n or not avfx(n):
        fail("internal allowlist: %r is not an AVFX cvar name" % n)
        continue
    if re.search(r'[*?\[\]]', n):
        fail("internal allowlist: %s is a pattern; exact names only" % n)
        continue
    for field in ("owner", "default", "consumer", "reason"):
        if not str(e.get(field, "")).strip():
            fail("internal allowlist %s: missing %s" % (n, field))
    if len(str(e.get("reason", ""))) < 40:
        fail("internal allowlist %s: reason is not a concrete justification" % n)
    if n in allow:
        fail("internal allowlist: duplicate entry %s" % n)
    allow[n] = e

for n in sorted(allow):
    if n not in registered:
        fail("internal allowlist %s is not registered anywhere — remove it" % n)
    if n in info:
        fail("internal allowlist %s also has a cvar-info entry — it is public, "
             "drop it from the allowlist" % n)
    if n in widgets:
        fail("internal allowlist %s is bound to a guided-menu widget — a menu "
             "control is public by definition" % n)

# ---------------------------------------------------------------------------
# 5. the gate itself
# ---------------------------------------------------------------------------
stale = sorted(n for n in info if avfx(n) and n not in registered)
for n in stale:
    fail("stale cvar-info: %s has an info entry but is not registered" % n)

menu_missing = sorted(n for n in widgets if n not in info)
for n in menu_missing:
    fail("guided-menu cvar %s has NO cvar-info entry — no Cvar Browser row and "
         "no inline console description (menus: %s)" % (n, ", ".join(sorted(widgets[n]))))

ghost = sorted(n for n in widgets if n not in registered)
for n in ghost:
    fail("guided-menu cvar %s is not registered anywhere — the widget edits a "
         "cvar that does not exist" % n)

public_missing = sorted(n for n in registered
                        if n not in info and n not in allow)
for n in public_missing:
    fail("public AVFX cvar %s has no cvar-info entry and is not on the internal "
         "allowlist — document it or classify it explicitly" % n)

# ---------------------------------------------------------------------------
# 6. reachability + capacity of the shared registry
# ---------------------------------------------------------------------------
def strip_comments(text):
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)
    return re.sub(r'//[^\n]*', ' ', text)


browser_raw = io.open(BROWSER, encoding="utf-8", errors="replace").read()
dispatch_raw = io.open(DISPATCH, encoding="utf-8", errors="replace").read()
# comments name the tables too; only real code proves reachability
browser = strip_comments(browser_raw)
registry = strip_comments(io.open(os.path.join(REPO, 'src/client/cvar_browser_registry.c'), encoding='utf-8').read())
if 'CBR_CvarCount()' not in browser or 'CBR_CvarAt(i)' not in browser:
    fail('cvar browser no longer consumes the merged registry')
dispatch = strip_comments(dispatch_raw)
for tab in ("q2prox_cvar_info_q2prox", "q2prox_cvar_info_q2pro"):
    # an actual indexed read of the array, not a mention of its name in a
    # comment or of a `_count` symbol that merely starts with it
    indexed = re.compile(re.escape(tab) + r'\s*\[')
    if not indexed.search(registry):
        fail("cvar browser no longer indexes %s — its entries would be "
             "unreachable in the browser" % tab)
    if not indexed.search(dispatch):
        fail("console cvar-info dispatcher no longer consults %s — its entries "
             "would be unreachable from the console" % tab)
cap = re.search(r'#define\s+CB_ENTRIES_MAX\s+(\d+)', browser_raw)
if not cap:
    fail("cvar browser capacity constant CB_ENTRIES_MAX not found")
else:
    if 'cb_entries_capacity = max(CB_ENTRIES_MAX, cb_entries_count)' not in browser:
        fail('CB_ENTRIES_MAX must be an allocation floor, not a limit')
    if 'Z_Realloc(cb_entries, cb_entries_capacity * sizeof(*cb_entries))' not in browser:
        fail('cvar browser must allocate the computed dynamic capacity')
    cap = 'dynamic'

# ---------------------------------------------------------------------------
# 7. report
# ---------------------------------------------------------------------------
inventory = {
    "registered_avfx": len(registered),
    "registered_from_runtime_manifest": len([n for n in manifest if avfx(n)]),
    "registered_composed_families": len(composed),
    "cvar_info_entries_total": len(entries),
    "cvar_info_entries_avfx": len([n for n in info if avfx(n)]),
    "guided_menu_widgets": len(widgets),
    "registered_avfx_names": sorted(registered),
    "documented_avfx_names": sorted(n for n in info if avfx(n)),
    "guided_menu_missing_info": menu_missing,
    "public_missing_info": public_missing,
    "explicit_internal": sorted(allow),
    "stale": stale,
    "browser_capacity": cap if isinstance(cap, (int, str)) else None,
}
io.open(INVENTORY, "w", encoding="utf-8", newline="\n").write(
    json.dumps(inventory, indent=2, ensure_ascii=False, sort_keys=True) + "\n")

if err:
    print("AVFX CVAR-INFO TRUTH GATE: FAIL (%d)" % len(err))
    for e in err[:40]:
        print("  -", e)
    if len(err) > 40:
        print("  ... %d more" % (len(err) - 40))
    sys.exit(1)

print("AVFX CVAR-INFO TRUTH GATE: OK")
print("  registered AVFX cvars ............ %d (runtime manifest %d, composed %d)"
      % (inventory["registered_avfx"],
         inventory["registered_from_runtime_manifest"],
         inventory["registered_composed_families"]))
print("  cvar-info entries ................ %d total, %d AVFX (browser capacity %s)"
      % (inventory["cvar_info_entries_total"], inventory["cvar_info_entries_avfx"],
         inventory["browser_capacity"]))
print("  guided-menu AVFX widgets ......... %d, missing metadata %d"
      % (inventory["guided_menu_widgets"], len(menu_missing)))
print("  public AVFX cvars missing info ... %d" % len(public_missing))
print("  explicit internal (allowlisted) .. %d" % len(allow))
print("  stale entries .................... %d" % len(stale))
print("  inventory written to ............. tools/data/avfx_cvar_info_inventory.json")
sys.exit(0)
