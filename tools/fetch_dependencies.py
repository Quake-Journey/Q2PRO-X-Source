#!/usr/bin/env python3
"""Download, verify and unpack the pinned Q2PRO-X build/runtime dependencies.

Reads DEPENDENCIES.json at the repository root. Every download is checked
against its pinned SHA-256 before anything is unpacked, and every unpacked
file against the archive's own manifest or the pinned file hashes.

* public-download items come from their upstream URLs (no credentials).
* private-release-asset items come from this repository's GitHub release and
  need read access to the repository. The token is taken, in this order, from
  GH_TOKEN / GITHUB_TOKEN, `gh auth token`, or `git credential fill` (Git
  Credential Manager). It is kept in memory only and never written or logged.

Safety: no absolute or `..` member paths, no links, existing files are never
overwritten with different content (use --force only for files this tool
placed before), nothing outside the repository root is written.

Usage:
  python tools/fetch_dependencies.py            # fetch everything that is missing
  python tools/fetch_dependencies.py --verify   # only verify what is unpacked
  python tools/fetch_dependencies.py --cache DIR  # keep downloads in DIR (default .deps-cache)
"""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import sys
import tempfile
import urllib.error
import urllib.parse
import urllib.request
import zipfile

ROOT = Path(__file__).resolve().parents[1]
SPEC = json.loads((ROOT / 'DEPENDENCIES.json').read_text(encoding='utf-8'))
STATE = ROOT / '.deps-state.json'
UA = 'q2prox-source-fetch/1'


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


class NoAuthRedirect(urllib.request.HTTPRedirectHandler):
    """Drop the Authorization header when GitHub redirects to its file CDN."""
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        new = super().redirect_request(req, fp, code, msg, headers, newurl)
        if new is not None and urllib.parse.urlsplit(newurl).netloc != urllib.parse.urlsplit(req.full_url).netloc:
            new.remove_header('Authorization')
        return new


def github_token():
    for name in ('GH_TOKEN', 'GITHUB_TOKEN'):
        if os.environ.get(name):
            return os.environ[name]
    try:
        p = subprocess.run(['gh', 'auth', 'token'], capture_output=True, text=True, timeout=30)
        if p.returncode == 0 and p.stdout.strip():
            return p.stdout.strip()
    except (OSError, subprocess.SubprocessError):
        pass
    env = dict(os.environ, GIT_TERMINAL_PROMPT='0')
    try:
        p = subprocess.run(['git', 'credential', 'fill'], input='protocol=https\nhost=github.com\n\n',
                           capture_output=True, text=True, timeout=120, env=env)
        for line in p.stdout.splitlines():
            if line.startswith('password='):
                return line.split('=', 1)[1]
    except (OSError, subprocess.SubprocessError):
        pass
    raise SystemExit('No GitHub credentials for the private release assets. Log in with '
                     '`gh auth login` or Git Credential Manager, or set GH_TOKEN, then retry.')


def download(url, dest, headers=None):
    opener = urllib.request.build_opener(NoAuthRedirect())
    req = urllib.request.Request(url, headers={'User-Agent': UA, **(headers or {})})
    tmp = dest.with_suffix(dest.suffix + '.part')
    with opener.open(req, timeout=300) as r, open(tmp, 'wb') as f:
        shutil.copyfileobj(r, f, 1 << 20)
    tmp.replace(dest)


def release_asset_url(item, token):
    repo, tag = SPEC['release']['repository'], item.get('tag', SPEC['release']['tag'])
    api = f'https://api.github.com/repos/{repo}/releases/tags/{urllib.parse.quote(tag, safe="")}'
    req = urllib.request.Request(api, headers={'User-Agent': UA, 'Authorization': 'Bearer ' + token,
                                               'Accept': 'application/vnd.github+json'})
    try:
        with urllib.request.urlopen(req, timeout=60) as r:
            release = json.load(r)
    except urllib.error.HTTPError as e:
        raise SystemExit(f'Cannot read release {tag} of {repo} (HTTP {e.code}). Read access to the repository is required.')
    for asset in release.get('assets', []):
        if asset['name'] == item['asset']:
            return asset['url']
    raise SystemExit(f'Release {tag} has no asset {item["asset"]}')


def fetch(item, cache, token_box):
    name = item.get('asset') or PurePosixPath(urllib.parse.urlsplit(item['url']).path).name
    dest = cache / name
    if dest.exists() and sha256_file(dest) == item['sha256']:
        return dest
    print(f'download {item["id"]}: {name}', flush=True)
    if item['kind'] == 'public-download':
        download(item['url'], dest)
    else:
        if token_box[0] is None:
            token_box[0] = github_token()
        url = release_asset_url(item, token_box[0])
        download(url, dest, {'Authorization': 'Bearer ' + token_box[0], 'Accept': 'application/octet-stream'})
    got = sha256_file(dest)
    if got != item['sha256']:
        dest.unlink()
        raise SystemExit(f'{name}: SHA-256 mismatch ({got}); the download was discarded')
    return dest


def safe_rel(rel):
    p = PurePosixPath(rel)
    if not rel or p.is_absolute() or '..' in p.parts or ':' in p.parts[0]:
        raise SystemExit(f'unsafe archive path: {rel!r}')
    return p


def plan_members(item, z):
    """Return [(member, target_rel)] for an item."""
    names = [i for i in z.infolist() if not i.is_dir()]
    rule = item.get('extract', {})
    out = []
    if 'pick' in rule:
        by_name = {i.filename: i for i in names}
        for src, dst in rule['pick'].items():
            if src not in by_name:
                raise SystemExit(f'{item["id"]}: archive lacks {src}')
            out.append((by_name[src], dst))
        return out
    strip, to = rule.get('strip', ''), rule.get('to', '.')
    keep = rule.get('members')
    for info in names:
        if (info.external_attr >> 16) & 0o170000 == 0o120000:
            raise SystemExit(f'{item["id"]}: symbolic link member refused: {info.filename}')
        if not info.filename.startswith(strip):
            continue
        rel = info.filename[len(strip):]
        if keep and not any(rel == k or (k.endswith('/') and rel.startswith(k)) for k in keep):
            continue
        out.append((info, str(PurePosixPath(to) / rel) if to != '.' else rel))
    return out


def expected_hashes(item, z):
    if item.get('manifest'):
        manifest = json.loads(z.read(item['manifest']))
        return {r['path']: r['sha256'] for r in manifest['files']}
    return dict(item.get('verify', {}))


def unpack(item, archive, force, placed):
    with zipfile.ZipFile(archive) as z:
        expected = expected_hashes(item, z)
        members = plan_members(item, z)
        if item.get('manifest'):
            listed = {dst for _, dst in members if dst != item['manifest']}
            if listed != set(expected):
                raise SystemExit(f'{item["id"]}: archive members differ from its manifest')
        for info, dst in members:
            if dst == item.get('manifest'):
                continue
            rel = safe_rel(dst)
            target = ROOT.joinpath(*rel.parts)
            data = z.read(info)
            want = expected.get(dst)
            if want and sha256_bytes(data) != want:
                raise SystemExit(f'{item["id"]}: {dst} does not match its pinned hash')
            if target.exists():
                if target.is_symlink() or not target.is_file():
                    raise SystemExit(f'refusing to replace non-file {target}')
                if sha256_file(target) == sha256_bytes(data):
                    placed[dst] = sha256_bytes(data)
                    continue
                if not (force and dst in placed):
                    raise SystemExit(f'{dst} exists with different content; not overwritten '
                                     '(move it away, or use --force for files this tool placed)')
            target.parent.mkdir(parents=True, exist_ok=True)
            tmp = target.with_name(target.name + '.fetch-tmp')
            tmp.write_bytes(data)
            tmp.replace(target)
            placed[dst] = sha256_bytes(data)
        for dst, want in expected.items():
            path = ROOT.joinpath(*safe_rel(dst).parts)
            if not path.is_file() or sha256_file(path) != want:
                raise SystemExit(f'{item["id"]}: {dst} missing or modified after unpacking')


def verify_only(state):
    bad = [rel for rel, h in state.items() if not (ROOT / rel).is_file() or sha256_file(ROOT / rel) != h]
    for item in SPEC['items']:
        for rel, h in item.get('verify', {}).items():
            if not (ROOT / rel).is_file() or sha256_file(ROOT / rel) != h:
                bad.append(rel)
    if bad:
        print('MODIFIED OR MISSING:\n  ' + '\n  '.join(sorted(set(bad))[:40]))
        return 1
    print(f'OK: {len(state)} unpacked dependency files match their pinned hashes')
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--verify', action='store_true')
    ap.add_argument('--force', action='store_true')
    ap.add_argument('--cache', default=str(ROOT / '.deps-cache'))
    ap.add_argument('--only', nargs='*', help='item ids')
    a = ap.parse_args()
    state = json.loads(STATE.read_text(encoding='utf-8')) if STATE.exists() else {}
    if a.verify:
        sys.exit(verify_only(state))
    cache = Path(a.cache)
    cache.mkdir(parents=True, exist_ok=True)
    token_box = [None]
    for item in SPEC['items']:
        if a.only and item['id'] not in a.only:
            continue
        archive = fetch(item, cache, token_box)
        unpack(item, archive, a.force, state)
        STATE.write_text(json.dumps(dict(sorted(state.items())), indent=1) + '\n', encoding='utf-8')
        print(f'ok {item["id"]}', flush=True)
    token_box[0] = None
    sys.exit(verify_only(state))


if __name__ == '__main__':
    main()
