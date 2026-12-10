#!/usr/bin/env python3
"""Every cvar the Q2PRO-X client really registers has a console/Cvar Browser/
menu hint in both languages.

PO 2026-10-03: «не все команды/переменные у нас имеют подсказки в консоли на
русском/английском, а также в cvar browser и в хинтах и всплывающих подсказках
у элементов меню - например, нет у cl_vis_player_parts_head».

Truth = the runtime registry (tools/dump_runtime_registry.py: `cvarlist -v`
after startup and after a map load of the real client; user-created `?` rows
excluded). By default the committed measured snapshot
tools/data/q2prox_runtime_registry.json (refresh: dump_runtime_registry.py
--snapshot after a build that adds or removes cvars). Documentation = what the PRODUCTION lookup returns: the real
src/client/q2prox_cvar_info.c and both cvar info tables (with their .inc
fragments and macro rows) are compiled with stub engine headers into a probe,
and every registered name is asked through Q2PROX_CvarInfo_Find() - the one
function the console inline info, the Cvar Browser and the menu hints call.

A name is covered when the lookup returns a row with an English description,
a Russian (Cyrillic) description and a value hint. Names on the internal
allowlists (tools/data/avfx_cvar_info_internal_allowlist.json and
tools/data/cvar_info_internal_allowlist.json: user data / engine-written
state, exact names, each with its reason) must stay undocumented and are not
gaps. Exit code = gaps + allowlist violations (capped at 255).

usage: check_cvar_info_coverage.py [--registry <registry.json>] [--json OUT] [--list]
       check_cvar_info_coverage.py --red   (proves the gate fails)
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CLIENT = ROOT / 'src/client'
SOURCES = ['q2prox_cvar_info.c', 'q2prox_cvar_info_q2prox.c', 'q2prox_cvar_info_q2pro.c']
ALLOWLISTS = [ROOT / 'tools/data/avfx_cvar_info_internal_allowlist.json',
              ROOT / 'tools/data/cvar_info_internal_allowlist.json']
CC = 'gcc' if os.name == 'nt' else 'cc'
FS = chr(0x1f)   # field separator in the probe output
RS = chr(0x1e)   # record separator (descriptions may hold newlines)

STUB_CLIENT_H = r'''/* probe stub: only what q2prox_cvar_info*.c use */
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "q2prox_cvar_info.h"
enum { COLOR_NONE, COLOR_RED, COLOR_GREEN, COLOR_YELLOW, COLOR_BLUE, COLOR_CYAN, COLOR_MAGENTA };
static inline void Com_SetColor(int c) { (void)c; }
#define Com_Printf(...) ((void)0)
static inline int Con_GetLineWidth(void) { return 80; }
static inline bool CL_RussianDisplayEnabled(void) { return false; }
#define Q_snprintf snprintf
'''

STUB_SHARED_H = '#include <stdbool.h>\n#include <stddef.h>\n'

PROBE_C = r'''#include "client.h"
#include <fcntl.h>
#ifdef _WIN32
#include <io.h>
#endif
/* one registered name per stdin line -> name FS found FS desc FS values FS desc_ru FS values_ru RS */
int main(void)
{
    char line[512];
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    while (fgets(line, sizeof(line), stdin)) {
        line[strcspn(line, "\r\n")] = 0;
        const q2prox_cvar_info_t *i = Q2PROX_CvarInfo_Find(line);
        printf("%s\x1f%d\x1f%s\x1f%s\x1f%s\x1f%s\x1e", line, i != NULL,
               i && i->desc ? i->desc : "", i && i->values ? i->values : "",
               i && i->desc_ru ? i->desc_ru : "", i && i->values_ru ? i->values_ru : "");
    }
    return 0;
}
'''


def build_probe(work, red=False):
    """copy the production sources next to stub headers and compile them"""
    for f in SOURCES + ['q2prox_cvar_info.h']:
        shutil.copy(CLIENT / f, work / f)
    for inc in CLIENT.glob('q2prox_cvar_info_*.inc'):
        shutil.copy(inc, work / inc.name)
    if red:
        # RED: the 2026-10-03 rows are cut out, so the gate must report gaps
        p = work / 'q2prox_cvar_info_q2prox.c'
        t = p.read_bytes().decode('utf-8')
        a = t.index('/* Q2PRO-X 2026-10-03 hint coverage')
        b = t.index('/* end 2026-10-03 hint coverage */')
        p.write_bytes((t[:a] + t[b:]).encode('utf-8'))
    (work / 'client.h').write_text(STUB_CLIENT_H)
    (work / 'shared').mkdir(exist_ok=True)
    (work / 'shared' / 'shared.h').write_text(STUB_SHARED_H)
    (work / 'probe.c').write_text(PROBE_C)
    exe = work / 'probe.exe'
    r = subprocess.run([CC, '-std=gnu11', '-w', '-I', str(work), 'probe.c'] + SOURCES + ['-o', str(exe)],
                       cwd=work, capture_output=True, text=True)
    if r.returncode:
        sys.exit('probe build failed:\n' + r.stderr[-4000:])
    return exe


def lookup(exe, names):
    r = subprocess.run([str(exe)], input='\n'.join(names).encode('utf-8'), capture_output=True, check=True)
    out = {}
    for rec in r.stdout.decode('utf-8', errors='replace').split(RS)[:-1]:
        name, found, desc, values, ru, ru_values = rec.split(FS)
        out[name] = dict(found=found == '1', desc=desc, values=values, ru=ru, ru_values=ru_values)
    return out


def allowlisted():
    out = {}
    for path in ALLOWLISTS:
        if not path.exists():
            continue
        for e in json.loads(path.read_text(encoding='utf-8'))['entries']:
            out[e['name']] = (path.name, e)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--registry', type=Path, default=ROOT / 'tools/data/q2prox_runtime_registry.json',
                    help='runtime registry (default: the committed measured snapshot)')
    ap.add_argument('--json', type=Path)
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--red', action='store_true')
    a = ap.parse_args()
    reg = json.loads(a.registry.read_text(encoding='utf-8'))
    runtime = sorted(reg['cvars'])
    allow = allowlisted()
    # family lookup contract: one trailing placeholder documents a lazily
    # created family; an empty suffix or a mid-name placeholder never matches
    family = {'cl_vis_player_model_color_zz_custom': True, 'cl_vis_player_model_color_': False,
              'cl_vis_player_parts_zz_head_color': False}
    with tempfile.TemporaryDirectory() as tmp:
        exe = build_probe(Path(tmp), red=a.red)
        info = lookup(exe, runtime + sorted(set(allow) - set(runtime)) + sorted(family))
    missing, incomplete, internal, violations = [], [], [], []
    for name, want in family.items():
        if name not in runtime and info[name]['found'] != want:
            violations.append('family lookup: %s %s' % (name, 'not found' if want else 'wrongly matched'))
    for name, (src, e) in sorted(allow.items()):
        for field in ('owner', 'default', 'consumer', 'reason'):
            if not str(e.get(field, '')).strip():
                violations.append('%s (%s): no %s' % (name, src, field))
        if not re.fullmatch(r'[A-Za-z0-9_]+', name):
            violations.append('%s (%s): exact names only' % (name, src))
        if name not in reg['cvars']:
            violations.append('%s (%s): allowlisted but never registered' % (name, src))
        if info[name]['found']:
            violations.append('%s (%s): allowlisted AND documented - drop one' % (name, src))
    for name in runtime:
        if name in allow:
            internal.append(name)
            continue
        r = info[name]
        if not r['found']:
            missing.append(name)
            continue
        problems = []
        if not r['desc'].strip():
            problems.append('no EN description')
        if not re.search('[\u0400-\u04ff]', r['ru']):
            problems.append('no Russian description')
        if not r['values'].strip():
            problems.append('no value hint')
        if problems:
            incomplete.append((name, problems))
    fam = Counter(re.match(r'([A-Za-z]+_?[A-Za-z]*)', n).group(1) for n in missing + [n for n, _ in incomplete])
    summary = dict(registered=len(runtime), covered=len(runtime) - len(missing) - len(incomplete) - len(internal),
                   internal=len(internal), missing=len(missing), incomplete=len(incomplete),
                   allowlist_violations=len(violations), gaps_by_family=dict(fam.most_common()))
    print(json.dumps(summary, indent=1))
    if a.list:
        for n in missing:
            print('MISSING', n)
        for n, p in incomplete:
            print('INCOMPLETE', n, '; '.join(p))
    for v in violations:
        print('ALLOWLIST', v)
    if a.json:
        a.json.write_text(json.dumps(dict(summary=summary, missing=missing, incomplete=incomplete,
                                          internal=internal, violations=violations), indent=1, ensure_ascii=False),
                          encoding='utf-8')
    bad = len(missing) + len(incomplete) + len(violations)
    if a.red:
        print('RED: gate %s' % ('caught the cut rows' if bad else 'MISSED the cut rows'))
        return 0 if bad else 1
    print('PASS: every registered cvar has a bilingual hint' if not bad else 'FAIL: %d gaps' % bad)
    return min(255, bad)


if __name__ == '__main__':
    sys.exit(main())
