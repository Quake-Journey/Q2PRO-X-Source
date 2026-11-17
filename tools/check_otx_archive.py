"""Native check of the OpenTDM-X updater archive core (src/client/otx_archive.c).

Builds good archives with zipfile and malicious ones byte by byte, compiles
tests/test_otx_archive.c + src/client/otx_archive.c with the MinGW gcc and the
zlib of the client build, runs it in a fresh --out directory, then checks the
extracted trees, that nothing escaped its destination, and OTX_Sha256File
against hashlib on a generated 5 MB file.

Usage: python tools/check_otx_archive.py --out NEWDIR [--build BUILD_DIR] [--cc GCC]
"""
import argparse
import hashlib
import json
import random
import re
import shutil
import struct
import subprocess
import sys
import zipfile
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
NO_WINDOW = getattr(subprocess, 'CREATE_NO_WINDOW', 0)

KB, MB = 1024, 1024 * 1024
DEFAULT_LIMITS = (1000, 64 * MB, 256 * MB)      # max_entries, max_entry_size, max_total_size

LFH = struct.Struct('<IHHHHHIIIHH')             # 30-byte local file header
CDH = struct.Struct('<IHHHHHHIIIHHHHHII')       # 46-byte central directory header
EOCD = struct.Struct('<IHHHHIIH')               # 22-byte end of central directory record
UNIX = 3 << 8 | 20                              # "version made by": Unix host, spec 2.0
# Faults only visible while streaming data: partial output inside the destination is allowed.
STREAM_STAGE = {'bad_crc', 'size_smaller', 'size_larger', 'corrupt_deflate', 'deflate_truncated',
                'deflate_trailing_bytes', 'exclusive_existing', 'cancel_stored', 'cancel_deflated'}

lines = []


def report(ok, name, detail):
    line = f"{'PASS' if ok else 'FAIL'} {name}: {detail}"
    lines.append(line)
    print(line, flush=True)
    return ok


def run(cmd, **kw):
    return subprocess.run([str(c) for c in cmd], creationflags=NO_WINDOW, **kw)


# ---------------------------------------------------------------------------
# Toolchain discovery
# ---------------------------------------------------------------------------

def command_tokens(entry):
    return [a or b for a, b in re.findall(r'"([^"]*)"|(\S+)', entry['command'])]


def client_entry(build):
    entries = json.loads((build / 'compile_commands.json').read_text(encoding='utf-8'))
    for suffix in ('/src/client/q2servers_cache_codec.c', '/src/client/main.c'):
        for e in entries:
            if e['file'].replace('\\', '/').endswith(suffix):
                return e, entries
    sys.exit('no src/client compile command in compile_commands.json')


def compile_options(entry):
    """Client flags without output/dependency/source arguments."""
    tokens = command_tokens(entry)
    opts, it = [], iter(tokens[1:])
    for t in it:
        if t in ('-o', '-MF', '-MQ'):
            next(it)
            continue
        if t in ('-MD', '-c') or t.replace('\\', '/').endswith(Path(entry['file']).name):
            continue
        opts.append(t)
    return tokens[0], opts


def find_zlib(build, entry, entries, opts, cc, objdir):
    """Include dirs and link inputs of the zlib the client build uses."""
    bdir = Path(entry['directory'])
    incs = []
    for t in opts:
        if t.startswith('-I') and 'zlib' in t.lower():
            p = (bdir / t[2:]).resolve()
            if p.is_dir() and p not in incs:
                incs.append(p)
    if not any((p / 'zlib.h').is_file() for p in incs):
        sys.exit(f'zlib.h not found in the client include dirs {incs}')

    libs = sorted(build.glob('subprojects/zlib*/libz.a'))
    if libs:
        return incs, libs, 'static library'
    objs = sorted(p for p in build.glob('subprojects/zlib*/libz.a.p/*') if p.suffix in ('.obj', '.o'))
    if objs:
        return incs, objs, 'build objects'
    # Last resort: recompile zlib's sources with the build's own commands.
    objdir.mkdir(parents=True, exist_ok=True)
    built = []
    for e in entries:
        if 'zlib' not in e['file'].lower() or 'libz.a.p' not in e.get('output', e['command']):
            continue
        _, zopts = compile_options(e)
        out = objdir / (Path(e['file']).stem + f'_{len(built)}.o')
        run([cc, *zopts, '-c', e['file'], '-o', out], cwd=e['directory'], check=True)
        built.append(out)
    if not built:
        sys.exit('no zlib library, objects or sources found in the build')
    return incs, built, 'recompiled sources'


# ---------------------------------------------------------------------------
# Raw ZIP writer for malicious fixtures
# ---------------------------------------------------------------------------

def deflate_raw(data, level=9):
    c = zlib.compressobj(level, zlib.DEFLATED, -15)
    return c.compress(data) + c.flush()


def ent(name, content=b'', method=8, **kw):
    e = dict(name=name, content=content, method=method)
    e.update(kw)
    return e


def raw_zip(entries, comment=b'', zip64_locator=False):
    """Every field overridable: payload, crc, csize, usize, flags, made_by, attr,
    extra, disk, offset, local_name, local_method; flag 8 writes a data descriptor."""
    out, central = bytearray(), bytearray()
    for e in entries:
        name = e['name'] if isinstance(e['name'], bytes) else e['name'].encode('latin-1')
        content, method = e['content'], e['method']
        payload = e.get('payload')
        if payload is None:
            payload = deflate_raw(content) if method == 8 else content
        crc = e.get('crc', zlib.crc32(content))
        csize, usize = e.get('csize', len(payload)), e.get('usize', len(content))
        flags = e.get('flags', 0)
        lname = e.get('local_name', name)
        lname = lname if isinstance(lname, bytes) else lname.encode('latin-1')
        offset = len(out)
        local = (0, 0, 0) if flags & 8 else (crc, csize, usize)
        out += LFH.pack(0x04034b50, 20, flags, e.get('local_method', method), 0, 0x21, *local,
                        len(lname), 0) + lname + payload
        if flags & 8:
            out += struct.pack('<IIII', 0x08074b50, crc, csize, usize)
        extra = e.get('extra', b'')
        central += CDH.pack(0x02014b50, e.get('made_by', 20), 20, flags, method, 0, 0x21, crc, csize, usize,
                            len(name), len(extra), 0, e.get('disk', 0), 0, e.get('attr', 0),
                            e.get('offset', offset)) + name + extra
    cd_off, n = len(out), len(entries)
    out += central
    if zip64_locator:
        z64 = len(out)
        out += struct.pack('<IQHHIIQQQQ', 0x06064b50, 44, 45, 45, 0, 0, n, n, len(central), cd_off)
        out += struct.pack('<IIQI', 0x07064b50, 0, z64, 1)
    out += EOCD.pack(0x06054b50, 0, 0, n, n, len(central), cd_off, len(comment)) + comment
    return bytes(out)


def patch_eocd(data, field_offset, fmt, value):
    b = bytearray(data)
    struct.pack_into(fmt, b, len(b) - EOCD.size + field_offset, value)
    return bytes(b)


def eocd_cd_offset(data):
    return struct.unpack_from('<I', data, len(data) - EOCD.size + 16)[0]


# ---------------------------------------------------------------------------
# Fixtures
# ---------------------------------------------------------------------------

def words(rng, size):
    vocab = [''.join(rng.choice('abcdefghijklmnopqrstuvwxyz') for _ in range(rng.randint(2, 9)))
             for _ in range(4000)]
    parts, total = [], 0
    while total < size:
        w = rng.choice(vocab) + rng.choice('  \n')
        parts.append(w)
        total += len(w)
    return ''.join(parts).encode()[:size]


def zipfile_bytes(path, files, dirs=(), comment=b'', unix=False):
    with zipfile.ZipFile(path, 'w') as zf:
        for d in dirs:
            zi = zipfile.ZipInfo(d.rstrip('/') + '/')
            zi.CRC = zi.compress_size = zi.file_size = 0
            if unix:
                zi.create_system = 3
                zi.external_attr = 0o40755 << 16
            zf.mkdir(zi)
        for name, (data, method) in files.items():
            zi = zipfile.ZipInfo(name, date_time=(2026, 10, 31, 12, 0, 0))
            zi.compress_type = method
            if unix:
                zi.create_system = 3
                zi.external_attr = 0o100644 << 16
            zf.writestr(zi, data, compresslevel=9 if method == zipfile.ZIP_DEFLATED else None)
        zf.comment = comment
    return path.read_bytes()


def build_fixtures(fx):
    """Returns (cases, good) -- cases: [(name, limits, expect)], good: {name: (files, dirs)}."""
    rng = random.Random(20261031)
    S, D = zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED
    cases, good = [], {}

    def add(name, data, expect, limits=DEFAULT_LIMITS):
        (fx / f'{name}.zip').write_bytes(data)
        cases.append((name, limits, expect))

    def add_good(name, files, dirs=(), comment=b'', unix=False, allow=False):
        zipfile_bytes(fx / f'{name}.zip', files, dirs, comment, unix)
        content = {n: d for n, (d, _) in files.items()}
        (fx / f'{name}.expect').write_text(''.join(
            f'{hashlib.sha256(d).hexdigest()} {len(d)} {n}\n' for n, d in content.items()), newline='\n')
        if allow:
            (fx / f'{name}.allow').write_text(''.join(f'{n}\n' for n in content), newline='\n')
        cases.append((name, DEFAULT_LIMITS, 'ok'))
        good[name] = (content, [d.rstrip('/') for d in dirs])

    # -- good archives ------------------------------------------------------
    add_good('good_nested', {
        'pkg/readme.txt': (b'OpenTDM-X package\n', S),
        'pkg/empty_stored.cfg': (b'', S),
        'pkg/empty_deflated.cfg': (b'', D),
        'pkg/maps/q2dm1.ent': (words(rng, 300 * KB), D),
        'pkg/bin/opentdm_x.dll': (rng.randbytes(2 * MB + 12345), D),
        'pkg/bin/stored_blob.bin': (rng.randbytes(700 * KB + 7), S),
        'pkg/docs/deep/a/b/c/notes.md': (words(rng, 3 * MB + 99), D),
        'top_level.txt': (b'top\n' * 1000, D),
    }, dirs=('pkg/', 'pkg/maps/', 'pkg/docs/', 'pkg/emptydir/'), allow=True)
    add_good('trailing_comment', {'a.txt': (b'alpha\n', D), 'b/c.txt': (b'charlie\n', S)},
             comment=b'OpenTDM-X package comment with a fake end record PK\x05\x06 inside it')
    add_good('good_unix_modes', {'bin/run.sh': (b'#!/bin/sh\n', D), 'data.bin': (rng.randbytes(5000), S)},
             dirs=('bin/',), unix=True)

    dd_files = {'dd/one.txt': words(rng, 50 * KB), 'dd/two.bin': rng.randbytes(9000)}
    add('good_datadesc', raw_zip([ent(n, d, method=8, flags=8) for n, d in dd_files.items()]), 'ok')
    (fx / 'good_datadesc.expect').write_text(''.join(
        f'{hashlib.sha256(d).hexdigest()} {len(d)} {n}\n' for n, d in dd_files.items()), newline='\n')
    good['good_datadesc'] = (dd_files, [])

    # -- names ----------------------------------------------------------------
    for name, member, expect in (
        ('trav_dotdot', '../otx_escape_dotdot.txt', "'..' path segment"),
        ('trav_inner', 'a/../../otx_escape_inner.txt', "'..' path segment"),
        ('trav_dir_entry', '../', "'..' path segment"),
        ('abs_slash', '/otx_escape_abs.txt', 'absolute path'),
        ('backslash', 'a\\otx_escape_bs.txt', 'backslash in name'),
        ('colon_ads', 'a.txt:evil', "':' in name"),
        ('drive_colon', 'C:/otx_escape_drive.txt', "':' in name"),
        ('reserved_aux', 'aux.txt', 'reserved Windows device name'),
        ('reserved_dir_con', 'dir/CON', 'reserved Windows device name'),
        ('reserved_com7', 'data/com7.cfg', 'reserved Windows device name'),
        ('space_name', 'a b.txt', 'space in name'),
        ('dot_segment', './a.txt', "'.' path segment"),
        ('trailing_dot', 'dir./a.txt', "path segment ends with '.'"),
        ('empty_segment', 'a//b.txt', 'empty path segment'),
        ('name_too_long', 'n' * 241, 'name longer than 240 bytes'),
        ('high_byte', b'caf\xe9.txt', 'byte outside printable ASCII'),
        ('windows_char', 'what?.txt', 'character forbidden on Windows'),
    ):
        add(name, raw_zip([ent('ok.txt', b'fine'), ent(member, b'payload')]), expect)
    # A 240-byte name passes validation (it reaches the manifest callback); 241 above does not.
    add('name_240_reaches_cb', raw_zip([ent('n' * 236 + '.txt', b'x')]), 'refused by the caller')
    (fx / 'name_240_reaches_cb.allow').write_text('other.txt\n', newline='\n')
    add('dup_case', raw_zip([ent('Readme.txt', b'1'), ent('README.TXT', b'2')]), 'case-insensitive duplicate')
    add('file_dir_entry_dup', raw_zip([ent('maps', b'1'), ent('MAPS/', b'', method=0)]),
        'case-insensitive duplicate')
    add('file_dir_collision', raw_zip([ent('a', b'file'), ent('A/b.txt', b'nested')]), 'which is a file entry')

    # -- entry kinds and flags ------------------------------------------------
    add('unix_symlink', raw_zip([ent('link', b'../../etc/passwd', method=0, made_by=UNIX,
                                     attr=0o120777 << 16)]), 'symbolic link')
    add('unix_fifo', raw_zip([ent('fifo', b'', method=0, made_by=UNIX, attr=0o010644 << 16)]), 'special file')
    add('unix_dir_mode_file', raw_zip([ent('notadir', b'x', method=0, made_by=UNIX, attr=0o040755 << 16)]),
        'Unix directory mode on a file entry')
    add('encrypted', raw_zip([ent('secret.txt', b'data', flags=1)]), 'encrypted entry')
    add('method_12', raw_zip([ent('bz.bin', b'BZh91AY&SY', method=12)]), 'unsupported compression method 12')
    add('dir_with_data', raw_zip([ent('d/', b'12345', method=0)]), 'directory entry with')
    add('stored_size_mismatch', raw_zip([ent('s.bin', b'abcdef', method=0, usize=7)]),
        'stored entry sizes differ')

    # -- ZIP64 / multi-disk -----------------------------------------------------
    z64extra = struct.pack('<HHQQ', 1, 16, 4, 4)
    add('zip64_marker', raw_zip([ent('big.bin', b'abcd', method=0, csize=0xFFFFFFFF, usize=0xFFFFFFFF,
                                     extra=z64extra)]), 'ZIP64 size/offset marker')
    add('zip64_extra_only', raw_zip([ent('big.bin', b'abcd', method=0, extra=z64extra)]), 'ZIP64 extra field')
    add('zip64_locator', raw_zip([ent('a.txt', b'abc')], zip64_locator=True),
        'ZIP64 archive (end of central directory locator present)')
    add('multi_disk', patch_eocd(raw_zip([ent('a.txt', b'abc')]), 4, '<H', 1), 'multi-disk archive')
    add('entry_on_disk_1', raw_zip([ent('a.txt', b'abc', disk=1)]), 'multi-disk archive')

    # -- data integrity -------------------------------------------------------------
    body = words(rng, 200 * KB)
    add('bad_crc', raw_zip([ent('a.txt', body, crc=zlib.crc32(body) ^ 1)]), 'CRC-32 mismatch')
    add('size_smaller', raw_zip([ent('a.txt', body, usize=100 * KB)]), 'inflates to more than the declared')
    add('size_larger', raw_zip([ent('a.txt', body, usize=len(body) + 1)]), 'the central directory declares')
    add('corrupt_deflate', raw_zip([ent('a.txt', b'x' * 100, payload=b'\xff' * 64)]), 'corrupt deflate data')
    full = deflate_raw(body)
    add('deflate_truncated', raw_zip([ent('a.txt', body, payload=full[:len(full) // 2])]),
        'deflate stream is truncated')
    add('deflate_trailing_bytes', raw_zip([ent('a.txt', body, payload=full + b'\0' * 16)]),
        'follow the end of the deflate stream')
    add('local_name_mismatch', raw_zip([ent('a.txt', b'abc', local_name='b.txt')]), 'local header name differs')
    add('local_method_mismatch', raw_zip([ent('a.txt', b'abc', method=0, local_method=8)]),
        'local header method 8 differs from the central 0')
    add('local_outside', raw_zip([ent('a.txt', b'abc', offset=0x7FFFFFF0)]), 'local header lies outside the data area')
    add('data_past_cd', raw_zip([ent('a.txt', b'abc', method=0, csize=4000, usize=4000)]),
        'data runs past the start of the central directory')
    first = raw_zip([ent('a.bin', b'A' * 100, method=0), ent('b.bin', b'B' * 50, method=0)])
    covered = first[LFH.size + len('a.bin'):eocd_cd_offset(first)]
    add('overlap', raw_zip([ent('a.bin', b'A' * 100, method=0, csize=len(covered), usize=len(covered),
                                crc=zlib.crc32(covered)), ent('b.bin', b'B' * 50, method=0)]),
        'overlap in the file')

    # -- archive framing ------------------------------------------------------------
    small = zipfile_bytes(fx / '_small.zip', {'a.txt': (b'alpha\n' * 50, D), 'b.txt': (b'bravo\n' * 50, D),
                                              'c/d.txt': (b'delta\n' * 50, S)})
    (fx / '_small.zip').unlink()
    add('truncated_half', small[:len(small) // 2], 'end of central directory record not found')
    add('truncated_tail', small[:-5], 'end of central directory record not found')
    add('trailing_garbage', small + b'GARBAGE!', 'end of central directory record does not end the file')
    add('cd_offset_bad', patch_eocd(small, 16, '<I', eocd_cd_offset(small) - 1), 'does not end at the end record')
    add('empty_archive', zipfile_bytes(fx / 'empty_archive.zip', {}), 'archive has no entries')
    add('not_zip', random.Random(7).randbytes(4096), 'end of central directory record not found')

    # -- limits and callback ----------------------------------------------------------
    add('over_max_entry', raw_zip([ent('a.bin', rng.randbytes(5000))]), 'exceeds the per-entry limit',
        limits=(1000, 1000, 256 * MB))
    add('over_total', raw_zip([ent(f'{i}.bin', rng.randbytes(400 * KB)) for i in range(3)]),
        'past the total limit', limits=(1000, 64 * MB, 1 * MB))
    add('too_many', raw_zip([ent(f'{i}.txt', b'x') for i in range(5)]), 'too many entries (5, limit 4)',
        limits=(4, 64 * MB, 256 * MB))
    zeros = bytes(50 * MB)
    bomb = deflate_raw(zeros)
    if len(zeros) <= 1000 * len(bomb):
        sys.exit(f'ratio fixture too weak: {len(zeros)} -> {len(bomb)}')
    add('ratio_bomb', raw_zip([ent('zeros.bin', zeros, payload=bomb)]), 'compression ratio above 1000:1')
    zipfile_bytes(fx / 'cb_refuse.zip', {'a.txt': (b'a', D), 'b/c.txt': (b'c', D), 'evil.dll': (b'MZ', D)})
    (fx / 'cb_refuse.allow').write_text('a.txt\nb/c.txt\n', newline='\n')
    cases.append(('cb_refuse', DEFAULT_LIMITS, 'refused by the caller'))
    add('exclusive_existing', raw_zip([ent('a.txt', b'from the archive')]), 'cannot create file')
    # the caller's cancel flag stops inside an entry (stored and deflated)
    zipfile_bytes(fx / 'cancel_stored.zip', {'big.bin': (rng.randbytes(3 * MB), S)})
    cases.append(('cancel_stored', DEFAULT_LIMITS, 'cancelled'))
    zipfile_bytes(fx / 'cancel_deflated.zip', {'big.txt': (words(rng, 3 * MB), D)})
    cases.append(('cancel_deflated', DEFAULT_LIMITS, 'cancelled'))
    return cases, good


# ---------------------------------------------------------------------------
# Post-run checks
# ---------------------------------------------------------------------------

def tree(root):
    files, dirs = {}, set()
    for p in root.rglob('*'):
        rel = p.relative_to(root).as_posix()
        if p.is_dir():
            dirs.add(rel)
        else:
            files[rel] = p.read_bytes()
    return files, dirs


def post_checks(out, work, cases, good):
    ok = True
    for name, (files, dirs) in good.items():
        got_files, got_dirs = tree(work / name)
        same = set(got_files) == set(files) and all(got_files[n] == d for n, d in files.items())
        ok &= report(same and set(dirs) <= got_dirs, f'py-tree-{name}',
                     f'{len(files)} files byte-equal, {len(dirs)} directory entries present'
                     if same else f'tree differs: got {sorted(got_files)}')
    ok &= report(not (work / 'cb_refuse').exists(), 'py-cb-refuse-wrote-nothing',
                 'destination never created' if not (work / 'cb_refuse').exists() else 'destination exists')
    kept = (work / 'exclusive_existing' / 'a.txt').read_bytes()
    ok &= report(kept == b'keep me', 'py-exclusive-existing-untouched', repr(kept))

    allowed = {name for name, _, _ in cases} | {'exclusive_existing'}
    stray = [p.name for p in work.iterdir() if p.name not in allowed]
    escapes = [p for p in (out / 'otx_escape_dotdot.txt', work / 'otx_escape_dotdot.txt',
                           out / 'otx_escape_inner.txt', work / 'otx_escape_inner.txt',
                           Path(work.anchor) / 'otx_escape_abs.txt', out.parent / 'otx_escape_dotdot.txt')
               if p.exists()]
    escapes += [p for p in out.rglob('otx_escape_*')]
    ok &= report(not stray and not escapes, 'py-nothing-escaped',
                 'work dir holds only case destinations; no escape target exists'
                 if not stray and not escapes else f'stray={stray} escapes={escapes}')
    # Everything except data/CRC/size faults and the existing-file case is caught before the first write.
    rejected = [name for name, _, expect in cases if expect != 'ok' and name not in STREAM_STAGE]
    leaked = [n for n in rejected if (work / n).exists()]
    ok &= report(not leaked, 'py-rejected-before-writing',
                 f'{len(rejected)} structurally rejected archives created nothing' if not leaked
                 else f'destinations created: {leaked}')
    partial = work / 'size_smaller' / 'a.txt'
    size = partial.stat().st_size if partial.exists() else -1
    ok &= report(0 <= size <= 100 * KB, 'py-size-smaller-capped',
                 f'partial output {size} bytes <= declared {100 * KB}')
    return ok


# ---------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--out', type=Path, required=True, help='new (or empty) output directory')
    ap.add_argument('--build', type=Path, default=ROOT.parent / 'build-win64',
                    help='client build dir with compile_commands.json')
    ap.add_argument('--cc', help='override the compiler')
    args = ap.parse_args()

    out = args.out.resolve()
    if out.exists() and any(out.iterdir()):
        sys.exit(f'--out must be a new or empty directory: {out}')
    fx, work = out / 'fixtures', out / 'work'
    for d in (fx, work):
        d.mkdir(parents=True, exist_ok=True)

    entry, entries = client_entry(args.build)
    cc_name, opts = compile_options(entry)
    cc = shutil.which(args.cc or cc_name)
    if not cc:
        sys.exit(f'compiler {args.cc or cc_name} not found on PATH')
    incs, zlibs, zkind = find_zlib(args.build.resolve(), entry, entries, opts, cc, out / 'zlib_obj')
    print(f'compiler: {cc}')
    print(f'zlib include: {"; ".join(map(str, incs))}')
    print(f'zlib link ({zkind}): {"; ".join(map(str, zlibs[:3]))}{" ..." if len(zlibs) > 3 else ""}')

    ok = True
    syntax = run([cc, *opts, '-Werror', '-fsyntax-only', ROOT / 'src/client/otx_archive.c'],
                 cwd=entry['directory'], capture_output=True, text=True)
    ok &= report(syntax.returncode == 0, 'py-client-flags-syntax',
                 'otx_archive.c compiles warning-free with the client flags' if syntax.returncode == 0
                 else syntax.stderr.strip())

    exe = out / 'test_otx_archive.exe'
    build = run([cc, '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-Wstrict-prototypes',
                 '-Wmissing-prototypes', '-Wpointer-arith', '-Werror=vla', '-D__USE_MINGW_ANSI_STDIO=1',
                 '-D_FILE_OFFSET_BITS=64', *[f'-I{p}' for p in incs],
                 ROOT / 'tests/test_otx_archive.c', ROOT / 'src/client/otx_archive.c', *zlibs, '-o', exe],
                capture_output=True, text=True)
    if not report(build.returncode == 0, 'py-compile-test', str(exe) if build.returncode == 0
                  else build.stderr.strip()):
        return 1

    cases, good = build_fixtures(fx)
    (work / 'exclusive_existing').mkdir()
    (work / 'exclusive_existing' / 'a.txt').write_bytes(b'keep me')

    sha_file = out / 'sha_5mb.bin'
    blob = random.Random(5).randbytes(5 * MB + 4321)
    sha_file.write_bytes(blob)
    argv = [exe, fx, work, f'sha256|{sha_file}|{hashlib.sha256(blob).hexdigest()}|{len(blob)}']
    argv += [f'{name}|{lim[0]}|{lim[1]}|{lim[2]}|{"ok" if expect == "ok" else "fail:" + expect}'
             for name, lim, expect in cases]
    print(f'running {exe.name} with {len(cases)} archive cases')
    res = run(argv, capture_output=True, text=True, timeout=600)
    (out / 'test_output.txt').write_text(res.stdout + res.stderr, newline='\n')
    print(res.stdout, end='')
    if res.stderr:
        print(res.stderr, end='')
    native_ok = res.returncode == 0 and re.search(r'^RESULT: \d+ passed, 0 failed$', res.stdout, re.M)
    ok &= report(bool(native_ok), 'py-native-exit', f'exit {res.returncode}')
    ok &= post_checks(out, work, cases, good)

    print(f"CHECK: {'PASS' if ok else 'FAIL'}")
    (out / 'check_output.txt').write_text('\n'.join(lines + [f"CHECK: {'PASS' if ok else 'FAIL'}"]) + '\n',
                                          newline='\n')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
