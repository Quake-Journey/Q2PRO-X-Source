"""Where the config writer stores OpenTDM-X cvars, asked from the production
ownership module (src/common/q2prox_config_ownership.c) through the existing
standalone harness (tests/test_q2prox_config_migration.c classify-batch):
catalog cvars GLOBAL even when a cfg creates them before any catalog knows
them, host cvars GLOBAL, the updater test source session-only.

usage: check_otx_config_ownership.py NEWDIR"""
import json
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = Path(sys.argv[1])
OUT.mkdir(parents=True)
exe = OUT / 'cfg_harness.exe'
subprocess.run([shutil.which('gcc'), '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', str(ROOT / 'inc'),
                str(ROOT / 'tests/test_q2prox_config_migration.c'),
                str(ROOT / 'src/common/q2prox_config_ownership.c'),
                str(ROOT / 'src/common/q2prox_session_only_registry.c'), '-o', str(exe)], check=True)
# name, archived, restricted, cheat, custom(user-created), game, serverinfo, static_global, static_local
rows = [
    ('cl_otx_cfg_hardcore', 1, 0, 0, 0, 0, 0, 1, 0),           # registered by the host
    ('cl_otx_cfg_future_param', 0, 0, 0, 1, 0, 0, 0, 0),       # `set` by a cfg before any catalog knows it
    ('cl_otx_cfg_bot15_style_maps', 1, 0, 0, 0, 0, 0, 1, 0),
    ('cl_otx_cfg_BadName', 0, 0, 0, 1, 0, 0, 0, 0),            # not a catalog id
    ('cl_otx_update_mode', 1, 0, 0, 0, 0, 0, 1, 0),
    ('cl_otx_preset_last', 1, 0, 0, 0, 0, 0, 1, 0),
    ('cl_otx_update_source', 0, 0, 0, 0, 0, 0, 0, 0),
]
tsv = OUT / 'rows.tsv'
tsv.write_text(''.join('\t'.join(str(x) for x in r) + '\n' for r in rows), encoding='utf-8')
out = subprocess.run([str(exe), 'classify-batch', str(tsv)], capture_output=True, text=True, check=True).stdout
(OUT / 'classify.txt').write_text(out, encoding='utf-8')
res = {l.split('\t')[0]: l.split('\t')[1:] for l in out.splitlines() if '\t' in l}
ok = (res['cl_otx_cfg_hardcore'][0] == 'GLOBAL' and res['cl_otx_cfg_future_param'][0] == 'GLOBAL'
      and res['cl_otx_cfg_bot15_style_maps'][0] == 'GLOBAL' and res['cl_otx_cfg_BadName'][0] != 'GLOBAL'
      and res['cl_otx_update_mode'][0] == 'GLOBAL' and res['cl_otx_preset_last'][0] == 'GLOBAL'
      and res['cl_otx_update_source'][0] != 'GLOBAL')
(OUT / 'result.json').write_text(json.dumps({'rows': res, 'pass': ok}, indent=1), encoding='utf-8')
print(out)
print('OWNERSHIP:', 'PASS' if ok else 'FAIL')
raise SystemExit(0 if ok else 1)
