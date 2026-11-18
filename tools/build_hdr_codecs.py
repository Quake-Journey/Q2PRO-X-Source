"""Build the optional Win64 screenshot encoder DLL from pinned public inputs.

MSYS2's mingw64 development archives are extracted into the supplied build
cache, without installing packages. libavif is built with just the AOM codec.
The game and DLL exchange only pixels, scalar values and a byte callback.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
from urllib.request import urlopen


ARCHIVES = {
    'libjxl-0.13.0-1': '57b3181a0854aa362d3f40cec9aa1aa8292864e79ec0b911cfb090e1e4a34563',
    'aom-3.15.3-1': '58707d672f7ee2dfe259b4cc1e1fc4d1d00f7fbda659e01e76fb404ccc65b4c9',
    'libjpeg-turbo-3.2.1-1': '26474b95df3cb70abae8c74653d0ab0eb7ae22eeb2c2342c0d54313998a96b04',
    'highway-1.4.0-3': 'f75b4c243dacfed39dc9ce4c841f97cc09508fc09a94bd2fb8742552885a0c58',
    'brotli-1.2.1-1': '3163fae24021624b49d3372a6a7fe05c0f3e01b301e65fcbcb3a95557019fb2d',
    'lcms2-2.20-1': 'b2149919d54ac2520f1897e7fbe2bda9931c797b54fe9272f56857928d351d42',
}
AVIF_VERSION = '1.4.2'
AVIF_HASH = '2b645287340ba5a631d268b551dc2d72bd73ac33335962dd36dcdb6d8366921d'
UHDR_VERSION = '1.5.1'
UHDR_HASH = '54d3f36c1d2b56ef9b8e63fd3f5fcac56c2c4540f8a56e0cc952f5010d790191'
JXL_VERSION = '0.13.0'
JXL_HASH = '24d18c9af2d1f5a17730b3f8d3f70a5c16e5ac303f5d9d5fe9dc00cf7ca82af2'
SOURCE = Path(__file__).resolve().parents[1] / 'src/windows/hdr_codecs'


def digest(path):
    with path.open('rb') as src:
        return hashlib.file_digest(src, 'sha256').hexdigest()


def fetch(cache, url, sha256, name=None):
    path = cache / (name or url.rsplit('/', 1)[-1])
    if not path.is_file():
        temp = path.with_suffix(path.suffix + '.part')
        with urlopen(url, timeout=60) as response, temp.open('wb') as dest:
            shutil.copyfileobj(response, dest)
        if digest(temp) != sha256:
            raise ValueError(f'Unexpected SHA256 of {url}')
        temp.replace(path)
    if digest(path) != sha256:
        raise ValueError(f'Unexpected SHA256 of {path}')
    return path


def extract(path, destination, selected):
    with tarfile.open(path, 'r|*') as archive:
        archive.extractall(destination, members=(m for m in archive if selected(m)), filter='data')


def development_file(member):
    name = member.name
    return member.isfile() and (name.startswith(('mingw64/include/', 'mingw64/share/licenses/'))
                                or re.fullmatch(r'mingw64/lib/[^/]+(?<!\.dll)\.a', name))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cache', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--mingw', type=Path, default=Path('C:/msys64/mingw64'))
    parser.add_argument('--jobs', type=int, default=6)
    args = parser.parse_args()
    cache = args.cache.resolve()
    out = args.out.resolve()
    cache.mkdir(parents=True, exist_ok=True)
    out.parent.mkdir(parents=True, exist_ok=True)
    toolbin = args.mingw.resolve() / 'bin'
    roots = [(cache, 'codec-deps'), (SOURCE, 'src/windows/hdr_codecs')]
    prefix_flags = [f'-ffile-prefix-map={root}={label}' for root, label in roots]
    prefix_flags += [f'-ffile-prefix-map={root.as_posix()}={label}' for root, label in roots]
    env = dict(os.environ, PATH=str(toolbin) + os.pathsep + os.environ['PATH'])

    def run(cmd, **kwargs):
        return subprocess.run([str(arg) for arg in cmd], env=env, check=True, **kwargs)

    for package, sha256 in ARCHIVES.items():
        name = f'mingw-w64-x86_64-{package}-any.pkg.tar.zst'
        path = fetch(cache, f'https://mirror.msys2.org/mingw/mingw64/{name}', sha256)
        marker = cache / f'{name}.{sha256}.extracted'
        if not marker.exists():
            extract(path, cache, development_file)
            marker.touch()

    prefix = cache / 'mingw64'
    uhdr_archive = fetch(cache, f'https://codeload.github.com/google/libultrahdr/tar.gz/refs/tags/v{UHDR_VERSION}',
                         UHDR_HASH, f'ultrahdr-{UHDR_VERSION}.tar.gz')
    uhdr_source = cache / f'libultrahdr-{UHDR_VERSION}'
    if not (uhdr_source / 'CMakeLists.txt').exists():
        extract(uhdr_archive, cache, lambda member: member.isfile())
    uhdr_build = cache / 'uhdr-build'
    run(['cmake', '-S', uhdr_source, '-B', uhdr_build, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
         f'-DCMAKE_C_FLAGS={" ".join(prefix_flags)}', f'-DCMAKE_CXX_FLAGS={" ".join(prefix_flags)}',
         f'-DCMAKE_C_COMPILER={toolbin / "gcc.exe"}', f'-DCMAKE_CXX_COMPILER={toolbin / "g++.exe"}',
         '-DBUILD_SHARED_LIBS=OFF', '-DUHDR_BUILD_EXAMPLES=OFF', '-DUHDR_BUILD_TESTS=OFF',
         '-DUHDR_ENABLE_GLES=OFF', f'-DJPEG_LIBRARY={(prefix / "lib/libjpeg.a").as_posix()}',
         f'-DJPEG_INCLUDE_DIR={(prefix / "include").as_posix()}'])
    run(['cmake', '--build', uhdr_build, '--parallel', args.jobs])
    source = cache / f'libavif-{AVIF_VERSION}'
    avif_archive = fetch(cache, f'https://codeload.github.com/AOMediaCodec/libavif/tar.gz/refs/tags/v{AVIF_VERSION}',
                         AVIF_HASH, f'libavif-{AVIF_VERSION}.tar.gz')
    if not (source / 'CMakeLists.txt').exists():
        extract(avif_archive, cache, lambda member: member.isfile())
    build = cache / 'avif-build'
    run(['cmake', '-S', source, '-B', build, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
         f'-DCMAKE_C_FLAGS={" ".join(prefix_flags)}', f'-DCMAKE_CXX_FLAGS={" ".join(prefix_flags)}',
         f'-DCMAKE_C_COMPILER={toolbin / "gcc.exe"}', '-DBUILD_SHARED_LIBS=OFF',
         '-DAVIF_BUILD_APPS=OFF', '-DAVIF_BUILD_TESTS=OFF', '-DAVIF_LIBYUV=OFF',
         '-DAVIF_LIBSHARPYUV=OFF', '-DAVIF_LIBXML2=OFF', '-DAVIF_CODEC_AOM=SYSTEM',
         f'-DAOM_LIBRARY={prefix / "lib/libaom.a"}', f'-DAOM_INCLUDE_DIR={prefix / "include"}'])
    run(['cmake', '--build', build, '--parallel', args.jobs])
    # The stock static jxl_cms archive refers to DLL-imported Highway
    # functions in this one translation unit. Compile that unit for static
    # Highway, using the remaining CMS objects from the same release.
    jxl_archive = fetch(cache, f'https://codeload.github.com/libjxl/libjxl/tar.gz/refs/tags/v{JXL_VERSION}',
                        JXL_HASH, f'libjxl-{JXL_VERSION}.tar.gz')
    jxl_source = cache / f'libjxl-{JXL_VERSION}'
    cms_source = jxl_source / 'lib/jxl/cms/jxl_cms.cc'
    if not cms_source.exists():
        extract(jxl_archive, cache, lambda member: member.isfile())
    cms_obj = cache / 'jxl_cms_static.o'
    run([toolbin / 'g++.exe', '-std=c++17', '-O2', *prefix_flags, '-DJXL_CMS_STATIC_DEFINE', '-DJXL_STATIC_DEFINE',
         '-I', jxl_source, '-I', prefix / 'include', '-c', cms_source, '-o', cms_obj])
    obj = cache / 'hdr_codecs.o'
    run([toolbin / 'gcc.exe', '-std=c11', '-O2', *prefix_flags, '-Wall', '-Wextra', '-Werror',
         '-DJXL_STATIC_DEFINE', '-DJXL_THREADS_STATIC_DEFINE', '-DAVIF_STATIC_DEFINE', '-DUHDR_STATIC_DEFINE',
         '-I', source / 'include', '-I', uhdr_source, '-I', prefix / 'include', '-c', SOURCE / 'encode.c', '-o', obj])
    libraries = ('jxl', 'jxl_threads', 'jxl_cms', 'jpeg', 'aom', 'hwy',
                 'hwy_contrib', 'brotlienc', 'brotlidec', 'brotlicommon', 'lcms2')
    temp = cache / 'linked' / out.name
    temp.parent.mkdir(exist_ok=True)
    run([toolbin / 'g++.exe', '-shared', '-s', '-static', '-static-libgcc', '-static-libstdc++',
         '-Wl,--exclude-all-symbols', '-o', temp, obj, cms_obj, '-Wl,--start-group', build / 'libavif.a',
         uhdr_build / 'libuhdr.a',
         *(prefix / 'lib' / f'lib{lib}.a' for lib in libraries), '-Wl,--end-group'])
    report = run([toolbin / 'objdump.exe', '-p', temp], capture_output=True, text=True).stdout
    imports = sorted(re.findall(r'DLL Name: (\S+)', report))
    if not imports or not all(re.fullmatch(r'(?i)(kernel32|msvcrt|ucrtbase|api-ms-win-crt-[\w-]+)\.dll', dll)
                              for dll in imports):
        raise ValueError(f'Unexpected codec DLL imports: {imports}')
    if not re.search(r'^\s*\[\s*0\].*\bQ2PX_EncodeHDR_v1[ \t]*$', report, re.MULTILINE):
        raise ValueError('Codec entry point was not exported')
    shutil.copyfile(temp, out)
    receipt = {'sha256': digest(out), 'imports': imports, 'packages': ARCHIVES,
               'libavif': {'version': AVIF_VERSION, 'sha256': AVIF_HASH},
               'libultrahdr': {'version': UHDR_VERSION, 'sha256': UHDR_HASH},
               'jxl_cms': {'version': JXL_VERSION, 'sha256': JXL_HASH}}
    out.with_suffix('.json').write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
    print(json.dumps(receipt))


if __name__ == '__main__':
    main()
