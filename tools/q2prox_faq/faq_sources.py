"""Read-only readers for the Q2PRO-X client source used by the FAQ tools.

The FAQ knowledge base (faq.json) names cvars, console commands, slash quick
commands and menu pages.  These helpers read the client's own description
tables and menu files so the check can prove every name exists, and can tell
names present in an accepted (committed) revision from names that exist only
in uncommitted work in the tree.

Nothing here writes to the client tree.  Reading a committed revision uses
`git show <rev>:<path>`, which does not change repository state.
"""

from __future__ import annotations

import os
import re
import subprocess
from dataclasses import dataclass, field

CVAR_TABLE_FILES = [
    "src/client/q2prox_cvar_info_q2pro.c",
    "src/client/q2prox_cvar_info_q2prox.c",
]
CVAR_INC_GLOB_DIR = "src/client"
CVAR_INC_PREFIX = "q2prox_cvar_info_"
CMD_FILES = [
    "src/common/q2prox_cmd_catalog.c",
    "src/common/q2prox_cmd_reference.inc",
]
QUICK_FILE = "src/client/ru_input.c"
MENU_FILES = [
    "src/client/ui/q2pro-x.menu2",
    "src/client/ui/q2pro-x-mp.menu2",
]
CVAR_SOURCE_IDS = {"QX", "Q2P", "Q2S", "Q2B"}


# --------------------------------------------------------------------------
# file access: working tree or a committed revision
# --------------------------------------------------------------------------

class SourceReader:
    def __init__(self, tree: str, rev: str | None = None):
        self.tree = tree
        self.rev = rev

    def list_dir(self, rel_dir: str) -> list[str]:
        if self.rev is None:
            full = os.path.join(self.tree, rel_dir)
            return sorted(os.listdir(full))
        out = subprocess.run(
            ["git", "-C", self.tree, "ls-tree", "--name-only", f"{self.rev}:{rel_dir}"],
            capture_output=True, check=True)
        return sorted(out.stdout.decode("utf-8").split())

    def read(self, rel: str) -> str | None:
        if self.rev is None:
            full = os.path.join(self.tree, rel)
            if not os.path.exists(full):
                return None
            with open(full, "rb") as f:
                data = f.read()
        else:
            res = subprocess.run(["git", "-C", self.tree, "show", f"{self.rev}:{rel}"],
                                 capture_output=True)
            if res.returncode != 0:
                return None
            data = res.stdout
        return data.decode("utf-8", errors="replace")


def git_head(tree: str) -> str:
    res = subprocess.run(["git", "-C", tree, "rev-parse", "HEAD"], capture_output=True)
    return res.stdout.decode().strip() if res.returncode == 0 else ""


# --------------------------------------------------------------------------
# a small C tokenizer: enough for positional struct initializers
# --------------------------------------------------------------------------

def _c_string(text: str, i: int) -> tuple[bytes, int]:
    """Parse a C string literal starting at text[i] == '"'. Returns (bytes, end)."""
    out = bytearray()
    i += 1
    n = len(text)
    while i < n:
        c = text[i]
        if c == '"':
            return bytes(out), i + 1
        if c == "\\" and i + 1 < n:
            e = text[i + 1]
            if e == "x":
                j = i + 2
                while j < n and text[j] in "0123456789abcdefABCDEF":
                    j += 1
                out.append(int(text[i + 2:j], 16) & 0xFF)
                i = j
                continue
            if e in "01234567":
                j = i + 1
                while j < n and j < i + 4 and text[j] in "01234567":
                    j += 1
                out.append(int(text[i + 1:j], 8) & 0xFF)
                i = j
                continue
            simple = {"n": 10, "t": 9, "r": 13, "0": 0, "a": 7, "b": 8, "f": 12,
                      "v": 11, "\\": 92, '"': 34, "'": 39, "?": 63}
            if e in simple:
                out.append(simple[e])
                i += 2
                continue
            out.extend(e.encode("utf-8"))
            i += 2
            continue
        out.extend(c.encode("utf-8"))
        i += 1
    return bytes(out), n


def c_tokens(text: str):
    i = 0
    n = len(text)
    line_start = True
    while i < n:
        c = text[i]
        if c == "\n":
            line_start = True
            i += 1
            continue
        if c in " \t\r\f\v":
            i += 1
            continue
        if text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
            continue
        if text.startswith("/*", i):
            j = text.find("*/", i + 2)
            i = n if j < 0 else j + 2
            continue
        if c == "#" and line_start:
            # preprocessor line, honour backslash continuation
            while i < n:
                j = text.find("\n", i)
                if j < 0:
                    i = n
                    break
                if text[j - 1] == "\\":
                    i = j + 1
                    continue
                i = j
                break
            continue
        line_start = False
        if c == '"':
            val, i = _c_string(text, i)
            yield ("S", val)
            continue
        if c == "'":
            j = i + 1
            while j < n and text[j] != "'":
                j += 2 if text[j] == "\\" else 1
            yield ("C", text[i:j + 1])
            i = j + 1
            continue
        if c.isalnum() or c == "_":
            j = i
            while j < n and (text[j].isalnum() or text[j] in "_."):
                j += 1
            yield ("I", text[i:j])
            i = j
            continue
        yield ("P", c)
        i += 1


def c_brace_entries(text: str) -> list[list]:
    """Every `{ "string", ... }` initializer, as a list of field values.

    A field made only of string literals becomes one decoded str (adjacent
    literals concatenated); a lone identifier becomes ('ID', name); anything
    else becomes ('EXPR', joined text)."""
    toks = list(c_tokens(text))
    entries = []
    k = 0
    while k < len(toks) - 1:
        if toks[k] == ("P", "{") and toks[k + 1][0] == "S":
            depth = 1
            fields = []
            cur = []
            m = k + 1
            while m < len(toks) and depth > 0:
                t = toks[m]
                if t == ("P", "{"):
                    depth += 1
                    cur.append(t)
                elif t == ("P", "}"):
                    depth -= 1
                    if depth == 0:
                        if cur:
                            fields.append(_field_value(cur))
                        break
                    cur.append(t)
                elif t == ("P", ",") and depth == 1:
                    fields.append(_field_value(cur))
                    cur = []
                else:
                    cur.append(t)
                m += 1
            entries.append(fields)
            k = m + 1
            continue
        k += 1
    return entries


def _field_value(tokens):
    if tokens and all(t[0] == "S" for t in tokens):
        return b"".join(t[1] for t in tokens).decode("utf-8", errors="replace")
    if len(tokens) == 1 and tokens[0][0] == "I":
        if tokens[0][1] == "NULL":
            return None
        return ("ID", tokens[0][1])
    return ("EXPR", " ".join(str(t[1]) for t in tokens))


def _s(v):
    return v if isinstance(v, str) else None


# --------------------------------------------------------------------------
# description tables
# --------------------------------------------------------------------------

@dataclass
class ClientTables:
    cvars: dict = field(default_factory=dict)      # name -> info dict
    commands: dict = field(default_factory=dict)   # name -> info dict
    quick: dict = field(default_factory=dict)      # id -> info dict
    quick_by_primary: dict = field(default_factory=dict)  # "/video" or "/видео" -> id
    pages: dict = field(default_factory=dict)      # menu page -> info dict
    cvar_menus: dict = field(default_factory=dict) # cvar -> [row dicts]
    missing_files: list = field(default_factory=list)


def load_tables(reader: SourceReader, with_menus: bool = True) -> ClientTables:
    t = ClientTables()
    files = list(CVAR_TABLE_FILES)
    try:
        for name in reader.list_dir(CVAR_INC_GLOB_DIR):
            if name.startswith(CVAR_INC_PREFIX) and name.endswith(".inc"):
                files.append(f"{CVAR_INC_GLOB_DIR}/{name}")
    except (OSError, subprocess.CalledProcessError):
        pass
    for rel in files:
        text = reader.read(rel)
        if text is None:
            t.missing_files.append(rel)
            continue
        for e in c_brace_entries(text):
            if len(e) < 4 or not isinstance(e[0], str):
                continue
            src = e[3]
            if not (isinstance(src, tuple) and src[0] == "ID"
                    and (src[1] in CVAR_SOURCE_IDS or src[1].startswith("Q2PROX_CVAR_"))):
                continue
            t.cvars.setdefault(e[0], {
                "desc": _s(e[1]) or "", "values": _s(e[2]) or "",
                "source": src[1],
                "desc_ru": _s(e[4]) if len(e) > 4 else None,
                "values_ru": _s(e[5]) if len(e) > 5 else None,
                "file": rel,
            })
    for rel in CMD_FILES:
        text = reader.read(rel)
        if text is None:
            t.missing_files.append(rel)
            continue
        for e in c_brace_entries(text):
            if len(e) < 9 or not isinstance(e[0], str) or not isinstance(e[1], str):
                continue
            if not (isinstance(e[2], tuple) and e[2][1].startswith("G_")):
                continue
            t.commands.setdefault(e[1], {
                "id": e[0], "en_title": _s(e[5]), "ru_title": _s(e[6]),
                "en_desc": _s(e[7]), "ru_desc": _s(e[8]),
                "syntax": _s(e[9]) if len(e) > 9 else None, "file": rel,
            })
    text = reader.read(QUICK_FILE)
    if text is None:
        t.missing_files.append(QUICK_FILE)
    else:
        for e in c_brace_entries(text):
            if len(e) < 12 or not isinstance(e[0], str):
                continue
            if not (isinstance(e[1], tuple) and e[1][1].startswith("G_")):
                continue
            info = {
                "en_primary": _s(e[3]), "ru_primary": _s(e[4]),
                "en_title": _s(e[5]), "ru_title": _s(e[6]),
                "en_desc": _s(e[7]), "ru_desc": _s(e[8]),
                "console_action": _s(e[11]) if len(e) > 11 else None,
            }
            t.quick.setdefault(e[0], info)
            for p in (info["en_primary"], info["ru_primary"]):
                if p:
                    t.quick_by_primary[p.lower()] = e[0]
    if with_menus:
        for rel in MENU_FILES:
            text = reader.read(rel)
            if text is None:
                t.missing_files.append(rel)
                continue
            _parse_menu(text, rel, t)
    return t


# --------------------------------------------------------------------------
# menu2 files
# --------------------------------------------------------------------------

MENU_ARG_FLAGS = {
    "--status", "--status-ru", "--name-ru", "--items-ru", "--precision",
    "--format", "--color", "--display-scale", "--show-if", "--width",
    "--zero-label", "--zero-label-ru", "--altstatus", "--altstatus-ru", "--center",
}
MENU_ROW_TYPES = {"range", "toggle", "pairs", "values", "field", "bind",
                  "strings", "action", "custompresetname", "section", "blank"}


def menu_split(line: str) -> list[str]:
    out = []
    i = 0
    n = len(line)
    while i < n:
        c = line[i]
        if c.isspace():
            i += 1
            continue
        if line.startswith("//", i):
            break
        if c == '"':
            j = i + 1
            buf = []
            while j < n and line[j] != '"':
                if line[j] == "\\" and j + 1 < n:
                    buf.append(line[j + 1])
                    j += 2
                    continue
                buf.append(line[j])
                j += 1
            out.append("".join(buf))
            i = j + 1
            continue
        j = i
        while j < n and not line[j].isspace():
            j += 1
        out.append(line[i:j])
        i = j
    return out


def _parse_menu(text: str, rel: str, t: ClientTables):
    page = None
    profile = "mp" if rel.endswith("-mp.menu2") else "full"
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("//"):
            continue
        toks = menu_split(line)
        if not toks:
            continue
        kw = toks[0]
        if kw == "begin" and len(toks) > 1:
            page = toks[1]
            t.pages.setdefault(page, {"title_en": None, "title_ru": None,
                                      "profiles": [], "parents": []})
            if profile not in t.pages[page]["profiles"]:
                t.pages[page]["profiles"].append(profile)
            continue
        if kw == "end":
            page = None
            continue
        if page is None:
            continue
        if kw == "title" and len(toks) > 1:
            t.pages[page]["title_en"] = t.pages[page]["title_en"] or toks[1]
            continue
        if kw == "title-ru" and len(toks) > 1:
            t.pages[page]["title_ru"] = t.pages[page]["title_ru"] or toks[1]
            continue
        if kw not in MENU_ROW_TYPES:
            continue
        opts = {}
        k = 1
        while k < len(toks) and toks[k].startswith("--"):
            flag = toks[k]
            if flag in MENU_ARG_FLAGS and k + 1 < len(toks):
                opts[flag] = toks[k + 1]
                k += 2
            else:
                opts[flag] = True
                k += 1
        rest = toks[k:]
        label_en = rest[0] if rest else None
        label_ru = opts.get("--name-ru")
        if kw == "action":
            cmd = " ".join(rest[1:])
            for m in re.finditer(r"pushmenu\s+([A-Za-z0-9_]+)", cmd):
                target = m.group(1)
                t.pages.setdefault(target, {"title_en": None, "title_ru": None,
                                            "profiles": [], "parents": []})
                t.pages[target]["parents"].append({
                    "page": page, "label_en": label_en, "label_ru": label_ru,
                    "profile": profile})
            continue
        if kw in ("section", "blank"):
            continue
        if len(rest) >= 2:
            cvar = rest[1]
            t.cvar_menus.setdefault(cvar, []).append({
                "page": page, "type": kw, "label_en": label_en,
                "label_ru": label_ru, "profile": profile,
                "status_en": opts.get("--status"), "status_ru": opts.get("--status-ru"),
            })


def menu_path(t: ClientTables, page: str, lang: str = "ru", profile: str = "full",
              roots=("main", "options", "game")) -> list[str]:
    """Shortest breadcrumb of row labels from a root page to `page`."""
    from collections import deque
    key = "label_ru" if lang == "ru" else "label_en"
    seen = {page}
    q = deque([(page, [])])
    while q:
        cur, path = q.popleft()
        if cur in roots:
            return list(reversed(path))
        for p in t.pages.get(cur, {}).get("parents", []):
            if p["profile"] != profile or p["page"] in seen:
                continue
            seen.add(p["page"])
            label = (p.get(key) or p.get("label_en") or "").rstrip(".").rstrip("…").strip()
            q.append((p["page"], path + [label]))
    return []


# --------------------------------------------------------------------------
# registered defaults (best effort; the FAQ basis cites the exact place)
# --------------------------------------------------------------------------

CVAR_GET_RE = re.compile(r'Cvar_Get\(\s*"([A-Za-z0-9_]+)"\s*,\s*"([^"]*)"')


def scan_cvar_defaults(tree: str) -> dict:
    found: dict = {}
    for base in ("src",):
        for root, _dirs, files in os.walk(os.path.join(tree, base)):
            for fn in files:
                if not fn.endswith((".c", ".h", ".inc")):
                    continue
                full = os.path.join(root, fn)
                try:
                    with open(full, "rb") as f:
                        text = f.read().decode("utf-8", errors="replace")
                except OSError:
                    continue
                for m in CVAR_GET_RE.finditer(text):
                    rel = os.path.relpath(full, tree).replace("\\", "/")
                    line = text.count("\n", 0, m.start()) + 1
                    found.setdefault(m.group(1), []).append(
                        {"default": m.group(2), "file": rel, "line": line})
    return found
