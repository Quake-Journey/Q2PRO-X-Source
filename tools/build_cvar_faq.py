"""Validate the canonical bilingual FAQ against this client, then embed its player-facing fields."""
import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path

def locate(tree):
    local = tree / "tools/q2prox_faq"
    if (local / "faq.json").is_file():
        return local
    common = subprocess.check_output(["git", "-C", tree, "rev-parse", "--path-format=absolute", "--git-common-dir"], text=True).strip()
    return Path(common).parent / "tools/q2prox_faq"

def quote(text):
    return json.dumps(text, ensure_ascii=False)

def strings(values):
    return "(const char *const[]){" + ", ".join([*(quote(v) for v in values), "NULL"]) + "}"

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tree", type=Path)
    parser.add_argument("--locate", action="store_true")
    parser.add_argument("--input", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--depfile", type=Path)
    args = parser.parse_args()
    source = args.input or locate(args.tree) / "faq.json"
    if args.locate:
        print(source)
        return
    sys.path.insert(0, str(locate(args.tree)))
    import check_faq
    import faq_sources
    data = json.loads(source.read_bytes().decode("utf-8"))
    # Only a wholly absent optional feature permits excluding its designated questions.
    guards = {
        "hud.esports": ("src/client/esports.c", "CL_EsportsServer"),
        "hud.latency_meter": ("src/client/esports.c", "CL_EsportsInput"),
        "menu.animated_themes": ("src/client/ui/menu_weather.c", "UI_WeatherDraw"),
    }
    feature_sources = {path: (args.tree / path).read_text(encoding="utf-8")
                       for path, _ in guards.values() if (args.tree / path).is_file()}
    # Client additions travel with their source worktree. Validate every
    # link and player-facing string with the canonical FAQ checker.
    client_items = args.tree / 'tools/data/q2prox_faq_161.json'
    data['items'].extend(json.loads(client_items.read_text(encoding="utf-8")))
    kept = []
    for item in data["items"]:
        guard = guards.get(item["id"])
        if item["build"] == "hf8" and guard and guard[1] not in feature_sources.get(guard[0], ""):
            print("FAQ: skipping", item["id"], "(feature absent)")
        else:
            kept.append(item)
    with tempfile.TemporaryDirectory() as tmp:
        data["items"] = kept
        checked = Path(tmp) / "filtered.json"
        checked.write_text(json.dumps(data, ensure_ascii=False), encoding="utf-8")
        report = check_faq.check(str(checked), str(args.tree), "HEAD")
        if report.errors:
            raise SystemExit("\n".join(report.errors))
    cats = [c["id"] for c in data["categories"]]
    lines = ["/* Generated from the validated FAQ. */", "static const char *const cb_faq_categories[][2] = {"]
    for c in data["categories"]:
        lines.append("    {" + quote(c["en"]) + "," + quote(c["ru"]) + "},")
    lines += ["};", "static const cb_faq_t cb_faq_items[] = {"]
    for q in kept:
        parts = []
        for lang in ["en", "ru"]:
            parts.append("{" + ", ".join([quote(q["q"][lang]), quote(q["short"][lang]),
                         strings(q["details"][lang]), strings(q["keywords"][lang])]) + "}")
        lines.append("    {" + quote(q["id"]) + ", " + str(cats.index(q["category"])) +
                     ", {" + ", ".join(parts) + "}, {" +
                     ", ".join(strings(q.get(k, [])) for k in ["cvars","commands","quick","menus"]) + "}},")
    max_links = max(sum(len(q.get(k, [])) for k in ["cvars","commands","quick","menus"]) for q in kept)
    lines += ["};", f"enum {{ CB_FAQ_MAX_LINKS = {max(1, max_links)} }};", ""]
    args.output.write_text("\n".join(lines), encoding="utf-8")
    if args.depfile:
        paths = [source, source.parent / "source-references.json", Path(check_faq.__file__), Path(faq_sources.__file__)]
        paths.append(client_items)
        paths += [args.tree / f for f in faq_sources.CVAR_TABLE_FILES + faq_sources.CMD_FILES +
                  faq_sources.MENU_FILES + [faq_sources.QUICK_FILE] + list(feature_sources) if (args.tree / f).exists()]
        paths += list((args.tree/"src/client").glob("q2prox_cvar_info_*.inc"))
        def escape(path):
            return Path(path).as_posix().replace(" ", "\\ ").replace("#", "\\#")
        args.depfile.write_text(escape(args.output) + ": " + " ".join(escape(p) for p in paths) + "\n", encoding="utf-8")

if __name__ == "__main__":
    main()
