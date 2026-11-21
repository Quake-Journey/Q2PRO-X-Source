"""Check the Q2PRO-X FAQ knowledge base (faq.json) against its own rules and
against the client's description tables.

    python check_faq.py --tree <client worktree> [--faq faq.json] [--accepted-rev HEAD]

Checks:
  * schema: unique ids, known category, both languages filled, question ends
    with "?", keywords present, basis present and well-formed;
  * length limits from faq.json "limits" (glyphs and UTF-8 bytes);
  * every character can be drawn by the Cvar Browser font (ASCII, Russian
    Cyrillic and the CP1251 punctuation the browser maps);
  * no internal labels, agent names, owner abbreviations, "видеозапись",
    IPv4 addresses in player-visible text;
  * every related cvar / command / quick command / menu page exists in the
    client tree; names that exist only in uncommitted work (not in the
    accepted revision) require the item to be marked "build": "hf8";
  * every identifier-looking token in the text (name_with_underscore,
    +command, /slash) is declared in the item's related lists or "external";
  * basis files exist for the source prefixes that point at files;
  * an item with status "verified_calc" carries a calc: basis and says
    "расчёт"/"calculation" in its text.

Exit code 0 when there are no errors.  Warnings do not fail the run.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
import unicodedata

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import faq_sources as fs  # noqa: E402

DEFAULT_TREE = os.path.abspath(os.path.join(HERE, "..", ".."))

# Codepoints the Cvar Browser font atlas can draw (cvar_browser.c,
# cb_cp_to_cp1251): ASCII, А..я, Ё/ё and these CP1251 symbols.
EXTRA_GLYPHS = {
    0x2014, 0x2013, 0x00A7, 0x2026, 0x2018, 0x2019, 0x201C, 0x201D, 0x201A,
    0x201E, 0x00AB, 0x00BB, 0x2022, 0x2020, 0x2021, 0x00A0, 0x00A9, 0x00AE,
    0x00B0, 0x00B1, 0x00B5, 0x00B6, 0x00B7, 0x2116, 0x2030, 0x2039, 0x203A,
    0x20AC, 0x2122, 0x00A4, 0x00A6, 0x00AC, 0x00AD,
}

FORBIDDEN = [
    (re.compile(r"видеозапис", re.I), "use «демки», not «видеозапись»"),
    (re.compile(r"\b(PO|Codex|Claude|Fable|Opus|Sonnet)\b"), "internal agent/owner label"),
    (re.compile(r"\bHF ?\d+\b"), "internal hotfix label"),
    (re.compile(r"\b(?:\d{1,3}\.){3}\d{1,3}\b"), "IP address"),
    (re.compile(r"\bТЗ\b"), "internal label"),
    (re.compile(r"\bly\b"), "owner nickname"),
]

BASIS_PREFIXES = {'client': 'tree', 'server60': 'server60', 'mod60': 'mod60', 'opentdm10': 'opentdm10', 'doc60': 'doc60', 'guide': 'guide', 'report': 'report', 'card': 'card', 'calc': None}
with open(os.path.join(HERE, "source-references.json"), encoding="utf-8") as reference_file:
    REFERENCE_HASHES = json.load(reference_file)


TOKEN_UNDERSCORE = re.compile(r"(?<![\w/\\.])[+\-]?[A-Za-z][A-Za-z0-9]*_[A-Za-z0-9_]+(?:<[a-z]+>)?")
TOKEN_PLUS = re.compile(r"(?<![\w])\+[a-z][a-z_]+")
TOKEN_SLASH = re.compile(r"(?<![\w/\\.:])/[A-Za-zА-Яа-яЁё][A-Za-zА-Яа-яЁё0-9]*")


class Report:
    def __init__(self):
        self.errors: list[str] = []
        self.warnings: list[str] = []

    def err(self, where, msg):
        self.errors.append(f"{where}: {msg}")

    def warn(self, where, msg):
        self.warnings.append(f"{where}: {msg}")


def glyphs(s: str) -> int:
    return len(s)


def bad_chars(s: str) -> list[str]:
    out = []
    for ch in s:
        cp = ord(ch)
        if 0x20 <= cp <= 0x7E:
            continue
        if 0x0410 <= cp <= 0x044F or cp in (0x0401, 0x0451):
            continue
        if cp in EXTRA_GLYPHS:
            continue
        out.append(f"U+{cp:04X} {unicodedata.name(ch, '?')}")
    return out


def sentences(text: str) -> list[str]:
    # Same split the browser uses for descriptions: ". "
    return [p for p in text.split(". ") if p]


def item_texts(item, lang):
    q = item["q"][lang]
    s = item["short"][lang]
    d = item.get("details", {}).get(lang, [])
    return q, s, d


def check(faq_path: str, tree: str, accepted_rev: str) -> Report:
    rep = Report()
    with open(faq_path, "rb") as f:
        raw = f.read()
    if raw.startswith(b"\xef\xbb\xbf"):
        rep.err("faq.json", "file starts with a UTF-8 BOM")
    data = json.loads(raw.decode("utf-8"))
    limits = data["limits"]
    cats = {c["id"]: c for c in data["categories"]}
    for c in data["categories"]:
        for lang in ("ru", "en"):
            if not c.get(lang):
                rep.err(f"category {c['id']}", f"missing {lang} name")
            elif bad_chars(c[lang]):
                rep.err(f"category {c['id']}", f"unsupported glyphs {bad_chars(c[lang])}")

    wt = fs.load_tables(fs.SourceReader(tree))
    acc = fs.load_tables(fs.SourceReader(tree, accepted_rev), with_menus=True) if fs.git_head(tree) else wt
    for mf in wt.missing_files:
        rep.err("tree", f"missing source file {mf}")

    seen = set()
    counts = {}
    for item in data["items"]:
        iid = item.get("id", "?")
        w = f"item {iid}"
        if iid in seen:
            rep.err(w, "duplicate id")
        seen.add(iid)
        if not re.fullmatch(r"[a-z0-9]+(\.[a-z0-9_]+)+", iid):
            rep.err(w, "id must look like category.slug")
        cat = item.get("category")
        if cat not in cats:
            rep.err(w, f"unknown category {cat}")
        elif not iid.startswith(cat + "."):
            rep.err(w, "id prefix must equal the category")
        counts[cat] = counts.get(cat, 0) + 1
        build = item.get("build", "released")
        if build not in ("released", "hf8"):
            rep.err(w, f"unknown build {build}")
        status = item.get("status")
        if status not in ("verified", "verified_calc"):
            rep.err(w, f"unknown status {status}")

        all_text = {"ru": "", "en": ""}
        for lang in ("ru", "en"):
            q, s, d = item_texts(item, lang)
            if not q or not s:
                rep.err(w, f"empty question or short answer ({lang})")
                continue
            if not q.rstrip().endswith("?"):
                rep.err(w, f"question does not end with '?' ({lang})")
            if glyphs(q) > limits["question"]:
                rep.err(w, f"question too long ({lang}): {glyphs(q)} > {limits['question']}")
            if glyphs(s) > limits["short"]:
                rep.err(w, f"short answer too long ({lang}): {glyphs(s)} > {limits['short']}")
            if not isinstance(d, list):
                rep.err(w, f"details must be a list of paragraphs ({lang})")
                d = []
            for k, p in enumerate(d):
                if glyphs(p) > limits["paragraph"]:
                    rep.err(w, f"details[{k}] too long ({lang}): {glyphs(p)} > {limits['paragraph']}")
            for part in [q, s] + d:
                if "\n" in part or "\t" in part or "\r" in part:
                    rep.err(w, f"newline/tab inside text ({lang})")
                for sent in sentences(part):
                    if len(sent.encode("utf-8")) > limits["sentence_bytes"]:
                        rep.err(w, f"sentence over {limits['sentence_bytes']} bytes ({lang}): {sent[:60]}...")
                bc = bad_chars(part)
                if bc:
                    rep.err(w, f"glyphs the browser font cannot draw ({lang}): {sorted(set(bc))}")
            text = " ".join([q, s] + d)
            all_text[lang] = text
            if glyphs(text) > limits["item_glyphs"]:
                rep.err(w, f"item text too long ({lang}): {glyphs(text)} > {limits['item_glyphs']}")
            if len(text.encode("utf-8")) > limits["item_bytes"]:
                rep.err(w, f"item text over {limits['item_bytes']} UTF-8 bytes ({lang})")
            for rx, why in FORBIDDEN:
                m = rx.search(text)
                if m:
                    rep.err(w, f"{why} ({lang}): '{m.group(0)}'")
            has_cyr = re.search(r"[А-Яа-яЁё]", text) is not None
            if lang == "ru" and not has_cyr:
                rep.err(w, "Russian text has no Cyrillic")
            if lang == "en":
                # Cyrillic is allowed in EN only inside quoted Russian slash aliases.
                stripped = TOKEN_SLASH.sub("", text)
                if re.search(r"[А-Яа-яЁё]", stripped):
                    rep.err(w, "English text contains Cyrillic outside slash commands")
        if status == "verified_calc":
            if not any(b.startswith("calc:") for b in item.get("basis", [])):
                rep.err(w, "verified_calc item without a calc: basis")
            if "расчёт" not in all_text["ru"].lower() and "расчет" not in all_text["ru"].lower():
                rep.err(w, "calculation not named «расчёт» in Russian text")
            if "calculat" not in all_text["en"].lower():
                rep.err(w, "calculation not named in English text")

        kw = item.get("keywords", {})
        for lang in ("ru", "en"):
            lst = kw.get(lang, [])
            if len(lst) < limits["keywords_min"]:
                rep.err(w, f"fewer than {limits['keywords_min']} keywords ({lang})")
            for k in lst:
                if glyphs(k) > limits["keyword"]:
                    rep.err(w, f"keyword too long ({lang}): {k}")
                if bad_chars(k):
                    rep.err(w, f"keyword glyphs unsupported ({lang}): {k}")

        basis = item.get("basis", [])
        if not basis:
            rep.err(w, "empty basis")
        for b in basis:
            pref, _, rest = b.partition(":")
            if pref not in BASIS_PREFIXES:
                rep.err(w, f"unknown basis prefix in '{b}'")
                continue
            root = BASIS_PREFIXES[pref]
            if root is None:
                if not rest.strip():
                    rep.err(w, "empty calc basis")
                continue
            base = tree if root == "tree" else root
            path = rest.split("#", 1)[0].split(":", 1)[0].strip()
            if not path:
                rep.err(w, f"basis without a path: '{b}'")
                continue
            local = root == "tree" and os.path.isfile(os.path.join(tree, path))
            if not local and (pref + ":" + path) not in REFERENCE_HASHES:
                rep.err(w, f"basis file not found: {pref}:{path}")

        declared = set()
        hf8_names = []
        for cv in item.get("cvars", []):
            declared.add(cv)
            if cv not in wt.cvars:
                rep.err(w, f"cvar not in client tables: {cv}")
            elif cv not in acc.cvars:
                hf8_names.append(cv)
        for cmd in item.get("commands", []):
            declared.add(cmd)
            if cmd not in wt.commands:
                rep.err(w, f"command not in client command catalog: {cmd}")
            elif cmd not in acc.commands:
                hf8_names.append(cmd)
        for qid in item.get("quick", []):
            if qid not in wt.quick:
                rep.err(w, f"quick command id not found: {qid}")
                continue
            qd = wt.quick[qid]
            declared.update(x for x in (qd["en_primary"], qd["ru_primary"]) if x)
            if qid not in acc.quick:
                hf8_names.append(qid)
        for pg in item.get("menus", []):
            if pg not in wt.pages:
                rep.err(w, f"menu page not found: {pg}")
            elif pg not in acc.pages:
                hf8_names.append(pg)
        for ext in item.get("external", []):
            declared.add(ext)
        if hf8_names and build != "hf8":
            rep.err(w, f"names exist only in uncommitted work, mark build hf8: {hf8_names}")
        if build == "hf8" and not hf8_names:
            rep.warn(w, "marked hf8 but every related name is in the accepted revision")

        declared_l = {d.lower() for d in declared}
        for lang in ("ru", "en"):
            text = all_text[lang]
            for m in TOKEN_UNDERSCORE.finditer(text):
                tok = m.group(0).lstrip("+-")
                if tok.lower() not in declared_l and m.group(0).lower() not in declared_l:
                    rep.err(w, f"name in text not declared in related/external ({lang}): {m.group(0)}")
            for m in TOKEN_PLUS.finditer(text):
                if m.group(0).lower() not in declared_l:
                    rep.err(w, f"+command in text not declared ({lang}): {m.group(0)}")
            for m in TOKEN_SLASH.finditer(text):
                tok = m.group(0)
                if tok.lower() not in declared_l and tok.lower() not in wt.quick_by_primary:
                    rep.err(w, f"slash command not a known quick command ({lang}): {tok}")
                elif tok.lower() not in declared_l:
                    rep.err(w, f"slash command in text not declared in quick ({lang}): {tok}")

        if not (item.get("cvars") or item.get("commands") or item.get("quick")
                or item.get("menus") or item.get("external")):
            rep.warn(w, "no related cvars/commands/menus")

    rep.counts = counts
    rep.total = len(data["items"])
    rep.categories = [c["id"] for c in data["categories"]]
    for c in data["categories"]:
        if counts.get(c["id"], 0) == 0:
            rep.err(f"category {c['id']}", "has no items")
    return rep


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--faq", default=os.path.join(HERE, "faq.json"))
    ap.add_argument("--tree", default=DEFAULT_TREE, help="client worktree (read only)")
    ap.add_argument("--accepted-rev", default="HEAD",
                    help="revision holding the accepted build (default HEAD)")
    args = ap.parse_args()
    rep = check(args.faq, args.tree, args.accepted_rev)
    for x in rep.warnings:
        print("WARN ", x)
    for x in rep.errors:
        print("ERROR", x)
    print(f"items: {rep.total}")
    for c in rep.categories:
        print(f"  {c}: {rep.counts.get(c, 0)}")
    print(f"tree: {args.tree} (accepted revision {args.accepted_rev}: {fs.git_head(args.tree)[:9]})")
    print(f"result: {'PASS' if not rep.errors else 'FAIL'} "
          f"({len(rep.errors)} errors, {len(rep.warnings)} warnings)")
    return 0 if not rep.errors else 1


if __name__ == "__main__":
    sys.exit(main())
