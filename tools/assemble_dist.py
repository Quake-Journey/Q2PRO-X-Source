#!/usr/bin/env python3
"""Assemble a runnable Q2PRO-X client folder (without commercial Quake II data).

Copies the files listed in tools/runtime_layout.json from the repository and
the build directory into DIST, checks every repository-supplied file against
the hash of the accepted 1.6.1 HF5 distribution (text files with line endings
normalised) and writes DIST/DIST_MANIFEST.json. Existing files in DIST are
replaced only if this script placed them before (recorded in the manifest);
nothing else in DIST is touched.

Usage: python tools/assemble_dist.py --build build-win64 --dist dist
"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import sys

ROOT = Path(__file__).resolve().parents[1]
LAYOUT = json.loads((ROOT / 'tools' / 'runtime_layout.json').read_text(encoding='utf-8'))


def sha(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--build', default='build-win64')
    ap.add_argument('--dist', default='dist')
    a = ap.parse_args()
    build = (ROOT / a.build).resolve() if not Path(a.build).is_absolute() else Path(a.build)
    dist = (ROOT / a.dist).resolve() if not Path(a.dist).is_absolute() else Path(a.dist)
    old = {}
    if (dist / 'DIST_MANIFEST.json').exists():
        old = json.loads((dist / 'DIST_MANIFEST.json').read_text(encoding='utf-8')).get('files', {})
    files, errors = {}, []
    for row in LAYOUT['files']:
        src = (build if row['from'] == 'build' else ROOT) / row['path']
        dst = dist / row['dist']
        if not src.is_file():
            errors.append(f'missing {row["from"]} file {row["path"]} (run tools/fetch_dependencies.py / the build)')
            continue
        data = src.read_bytes()
        if row.get('text'):
            if hashlib.sha256(data.replace(b'\r\n', b'\n')).hexdigest() != row['sha256_lf']:
                errors.append(f'{row["path"]} differs from the accepted 1.6.1 HF5 content of {row["dist"]}')
        elif 'sha256' in row and hashlib.sha256(data).hexdigest() != row['sha256']:
            errors.append(f'{row["path"]} differs from the accepted 1.6.1 HF5 bytes of {row["dist"]}')
        if dst.exists() and row['dist'] not in old and sha(dst) != hashlib.sha256(data).hexdigest():
            errors.append(f'{dst} exists and was not placed by this script; not overwritten')
            continue
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)
        files[row['dist']] = {'sha256': hashlib.sha256(data).hexdigest(), 'bytes': len(data), 'from': row['from'], 'source': row['path']}
    if errors:
        print('DIST FAILED:\n  ' + '\n  '.join(errors[:40]))
        sys.exit(1)
    (dist / 'DIST_MANIFEST.json').write_text(json.dumps({'product': LAYOUT['product'], 'files': files}, indent=1) + '\n', encoding='utf-8')
    print(f'DIST OK: {len(files)} files in {dist}. Add your own Quake II baseq2 pak files to run it.')


if __name__ == '__main__':
    main()
