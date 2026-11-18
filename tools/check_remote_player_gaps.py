"""Build current and optional released-baseline RPL against behavioral tests."""
import argparse
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--baseline', help='Released source commit for a causal RED check')
    args = ap.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    cc = 'gcc' if os.name == 'nt' else 'cc'
    for label in (['baseline', 'current'] if args.baseline else ['current']):
        src = ROOT / 'src/client'
        flags = []
        if label == 'baseline':
            src = args.out / 'baseline'
            src.mkdir(exist_ok=True)
            for name in ('remote_player_lerp.c', 'remote_player_lerp.h'):
                data = subprocess.check_output(['git', '-C', str(ROOT), 'show',
                                                args.baseline + ':src/client/' + name])
                (src / name).write_bytes(data)
            flags = ['-DRPL_TEST_BASELINE']
        exe = args.out / (label + '.exe')
        command = [cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-O2', '-I' + str(src)]
        command += flags + [str(ROOT / 'tools/remote_player_lerp_gap_test.c'),
                            str(src / 'remote_player_lerp.c'), '-lm', '-o', str(exe)]
        build = subprocess.run(command, capture_output=True, text=True)
        (args.out / (label + '-build.txt')).write_text(build.stdout + build.stderr, encoding='utf8')
        if build.returncode:
            print(build.stderr)
            raise SystemExit(build.returncode)
        run = subprocess.run([str(exe)], capture_output=True, text=True)
        (args.out / (label + '.txt')).write_text(run.stdout + run.stderr, encoding='utf8')
        print(label, 'exit', run.returncode)
        print(run.stdout)
        if run.returncode:
            print(run.stderr[:4000])
        if (run.returncode != 0) != (label == 'baseline'):
            raise SystemExit('Unexpected behavioral result: ' + label)


if __name__ == '__main__':
    main()
