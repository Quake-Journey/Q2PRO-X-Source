#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Every console command the Q2PRO-X client really registers has a bilingual
hint (console on a bare typed command, Cvar Browser, menu tech hint).

PO 2026-10-03: «не все команды/переменные у нас имеют подсказки в консоли на
русском/английском, а также в cvar browser и в хинтах».

Truth = the runtime registry (`cmdlist` after startup and after a map load,
tools/dump_runtime_registry.py; default: the committed measured snapshot
tools/data/q2prox_runtime_registry.json). Documentation = what the PRODUCTION
lookup Q2PX_CmdCatalog_Describe() answers: src/common/q2prox_cmd_catalog.c
with its generated q2prox_cmd_reference.inc is compiled with stub engine
headers and asked for every registered name, in English and in Russian.

Also: the generated .inc must match tools/data/q2prox_cmd_reference.json
(gen_q2prox_cmd_reference.py --check, which validates the rows), and the
three consumers must still call the lookup. Exit code = gaps + violations.

usage: check_cmd_info_coverage.py [--registry R] [--list] [--red]
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CC = 'gcc' if os.name == 'nt' else 'cc'
FS, RS = chr(0x1f), chr(0x1e)

STUB_SHARED = '''#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#define q_countof(a) (sizeof(a) / sizeof((a)[0]))
'''
STUB_CMD = '''bool Cmd_Exists(const char *name);
unsigned Cmd_RegistryGeneration(void);
'''
PROBE = r'''#include <stdio.h>
#include <fcntl.h>
#ifdef _WIN32
#include <io.h>
#endif
#include "shared/shared.h"
#include "common/q2prox_cmd_catalog.h"
bool Cmd_Exists(const char *name) { (void)name; return true; }
unsigned Cmd_RegistryGeneration(void) { return 0; }
int main(void)
{
    char line[512];
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    while (fgets(line, sizeof(line), stdin)) {
        const char *en = NULL, *ru = NULL, *u1 = NULL, *u2 = NULL;
        line[strcspn(line, "\r\n")] = 0;
        bool a = Q2PX_CmdCatalog_Describe(line, false, &en, &u1);
        bool b = Q2PX_CmdCatalog_Describe(line, true, &ru, &u2);
        printf("%s\x1f%d\x1f%s\x1f%s\x1f%s\x1e", line, a && b,
               en ? en : "", ru ? ru : "", u1 ? u1 : "");
    }
    return 0;
}
'''


def build_probe(work, red=False):
    (work / 'shared').mkdir()
    (work / 'common').mkdir()
    (work / 'shared' / 'shared.h').write_text(STUB_SHARED)
    (work / 'common' / 'cmd.h').write_text(STUB_CMD)
    shutil.copy(ROOT / 'inc/common/q2prox_cmd_catalog.h', work / 'common' / 'q2prox_cmd_catalog.h')
    shutil.copy(ROOT / 'src/common/q2prox_cmd_catalog.c', work / 'q2prox_cmd_catalog.c')
    inc = (ROOT / 'src/common/q2prox_cmd_reference.inc').read_bytes().decode('utf-8')
    if red:
        # RED: keep only the first row of each generated table
        def first_only(text, head):
            a = text.index(head) + len(head)
            b = text.index('\n};', a)
            body = text[a:b]
            cut = body.find('\n{ ', 1)
            return text[:a] + (body[:cut + 1] if cut > 0 else body) + text[b:]
        inc = first_only(first_only(inc, 'static const q2px_cmdcat_entry_t cmdref[] = {\n'),
                         'static const cmdhint_t cmdhint[] = {\n')
    (work / 'q2prox_cmd_reference.inc').write_bytes(inc.encode('utf-8'))
    (work / 'probe.c').write_text(PROBE)
    exe = work / 'probe.exe'
    r = subprocess.run([CC, '-std=gnu11', '-w', '-I', str(work), 'probe.c', 'q2prox_cmd_catalog.c', '-o', str(exe)],
                       cwd=work, capture_output=True, text=True)
    if r.returncode:
        sys.exit('probe build failed:\n' + r.stderr[-4000:])
    return exe


def lookup(exe, names):
    r = subprocess.run([str(exe)], input='\n'.join(names).encode('utf-8'), capture_output=True, check=True)
    out = {}
    for rec in r.stdout.decode('utf-8', errors='replace').split(RS)[:-1]:
        name, found, en, ru, usage = rec.split(FS)
        out[name] = dict(found=found == '1', en=en, ru=ru, usage=usage)
    return out


def consumers():
    """the console, the menu and the Browser still reach the one lookup"""
    v = []
    con = (ROOT / 'src/client/console.c').read_text(encoding='utf-8', errors='replace')
    menu = (ROOT / 'src/client/ui/menu.c').read_text(encoding='utf-8', errors='replace')
    cb = (ROOT / 'src/client/cvar_browser.c').read_text(encoding='utf-8', errors='replace')
    if 'Q2PX_CmdCatalog_Describe(name, ru, &desc, &usage)' not in con or 'Con_PrintCommandHint(cmd + backslash)' not in con:
        v.append('console: a bare typed command no longer prints its hint')
    if menu.count('Menu_FormatCommandTechHint(') < 4 or 'Q2PX_CmdCatalog_Describe(' not in menu:
        v.append('menu: action/bitmap/keybind tech hints no longer carry the description')
    registry = (ROOT / 'src/client/cvar_browser_registry.c').read_text(encoding='utf-8')
    if ('CBR_CommandCount()' not in cb or 'CBR_CommandAt(' not in cb or
            'Q2PX_CmdCatalog_Count()' not in registry or 'Q2PX_CmdCatalog_Get(' not in registry):
        v.append('Browser: the Commands tab no longer walks the catalog')
    return v


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--registry', type=Path, default=ROOT / 'tools/data/q2prox_runtime_registry.json')
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--red', action='store_true')
    a = ap.parse_args()
    reg = json.loads(a.registry.read_text(encoding='utf-8'))
    cmds = sorted(reg['commands'])
    violations = consumers()
    gen = subprocess.run([sys.executable, str(ROOT / 'tools/gen_q2prox_cmd_reference.py'), '--check'],
                         capture_output=True, text=True)
    if gen.returncode:
        violations.append('generated table: ' + (gen.stdout + gen.stderr).strip().replace('\n', '; ')[:2000])
    with tempfile.TemporaryDirectory() as tmp:
        info = lookup(build_probe(Path(tmp), red=a.red), cmds)
    missing, incomplete = [], []
    for n in cmds:
        r = info[n]
        if not r['found']:
            missing.append(n)
        elif not r['en'].strip() or not re.search('[\u0400-\u04ff]', r['ru']) or not r['usage'].strip():
            incomplete.append(n)
    print(json.dumps(dict(registered=len(cmds), covered=len(cmds) - len(missing) - len(incomplete),
                          missing=len(missing), incomplete=len(incomplete), violations=len(violations)), indent=1))
    if a.list:
        for n in missing:
            print('MISSING', n)
        for n in incomplete:
            print('INCOMPLETE', n)
    for v in violations:
        print('VIOLATION', v)
    bad = len(missing) + len(incomplete) + len(violations)
    if a.red:
        print('RED: gate %s' % ('caught the cut rows' if missing else 'MISSED the cut rows'))
        return 0 if missing else 1
    print('PASS: every registered command has a bilingual hint' if not bad else 'FAIL: %d gaps' % bad)
    return min(255, bad)


if __name__ == '__main__':
    sys.exit(main())
