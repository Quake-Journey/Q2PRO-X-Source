#!/usr/bin/env python3
"""Q2PRO-X Beta12.1 (Codex R4): AVFX monster landing velocity only from a
valid consecutive pair of the same entity on one snapshot clock.

Compiles the PRODUCTION helper q2prox_monster_pair_vz_ (src/client/avfx.c)
and drives it with snapshot sequences.  The landing transition rule of the
call site (was_falling needs a valid sample, last_vz becomes the sample or 0)
is asserted in the source and replicated in the harness:

  * consecutive 10 Hz (x10 exactly) and exact 60 Hz (16/17 ms) falls land;
  * a known monster leaving PVS for 3 frames and reappearing lower, a dropped
    frame, a teleport event, slot reuse (model change) and a clock/rate change
    never produce a falling -> landed transition.

--red removes the validity condition and requires false landings.

usage: check_avfx_landing_pair_contract.py --out DIR [--red]
"""
import argparse
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CC = 'gcc' if os.name == 'nt' else 'cc'
NOWIN = getattr(subprocess, 'CREATE_NO_WINDOW', 0)
SIG = 'static bool q2prox_monster_pair_vz_('

HARNESS = r'''
#include <stdbool.h>
#include <stdio.h>
#include <math.h>
@HELPER@
typedef struct { float last_vz; } tracker_t;
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* one snapshot of the call site: returns whether a landing transition fired */
static bool step(tracker_t *t, bool oldvalid, int oldnum, int num, int prevsf, bool one_clock,
                 bool teleport, bool same_model, float zprev, float zcur, int pair_ms, float *vz_out)
{
    float vz = 0.0f;
    bool valid = q2prox_monster_pair_vz_(oldvalid, oldnum, num, prevsf, one_clock, teleport,
                                         same_model, zprev, zcur, pair_ms, &vz);
    bool was_falling = valid && (t->last_vz < -200.0f);
    bool landed = was_falling && (vz > -50.0f);
    t->last_vz = vz;
    if (vz_out) *vz_out = vz;
    return landed;
}

/* fall for `n` consecutive frames at `rate` (z drops 300 wu/s) */
static int fall(tracker_t *t, int num, float *z, int rate, int n)
{
    for (int i = 0; i < n; i++) {
        int ms = (int)(floor((num + 1) * 1000.0 / rate) - floor(num * 1000.0 / rate));
        float zp = *z; *z -= 300.0f * ms / 1000.0f; num++;
        CHECK(!step(t, true, num - 1, num, num - 1, true, false, true, zp, *z, ms, NULL), "no landing while falling");
    }
    return num;
}

int main(void)
{
    tracker_t t; float z, vz; int num;

    /* 10 Hz: x10 exactly, then a real landing */
    t.last_vz = 0; z = 500; num = fall(&t, 100, &z, 10, 4);
    step(&t, true, num - 1, num, num - 1, true, false, true, z + 30.0f, z, 100, &vz);
    CHECK(vz == -300.0f, "10 Hz velocity is x10 exactly (%f)", vz);
    num++;
    CHECK(step(&t, true, num - 1, num, num - 1, true, false, true, z, z, 100, NULL), "10 Hz landing detected");

    /* exact 60 Hz: 16/17 ms pairs, then a real landing */
    t.last_vz = 0; z = 500; num = fall(&t, 600, &z, 60, 12);
    CHECK(t.last_vz < -280.0f && t.last_vz > -320.0f, "60 Hz velocity over the 16/17 ms pair (%f)", t.last_vz);
    num++;
    CHECK(step(&t, true, num - 1, num, num - 1, true, false, true, z, z, 17, NULL), "60 Hz landing detected");

    /* known monster leaves PVS for 3 frames, reappears lower: prev = old_origin */
    t.last_vz = 0; z = 500; num = fall(&t, 200, &z, 10, 4);
    num += 4; z -= 200.0f;
    CHECK(!step(&t, true, num - 1, num, num - 4, true, false, true, z, z, 100, &vz) && vz == 0.0f,
          "re-entry after a gap is no sample and no landing");
    num++;
    CHECK(!step(&t, true, num - 1, num, num - 1, true, false, true, z, z, 100, NULL), "no late landing from stale history");

    /* dropped frame */
    t.last_vz = 0; z = 500; num = fall(&t, 300, &z, 10, 4);
    num += 2;
    CHECK(!step(&t, true, num - 2, num, num - 2, true, false, true, z, z, 100, NULL), "dropped frame: no landing");

    /* teleport event (prev = current copy) */
    t.last_vz = 0; z = 500; num = fall(&t, 400, &z, 10, 4); num++;
    CHECK(!step(&t, true, num - 1, num, num - 1, true, true, true, z, z, 100, NULL), "teleport: no landing");

    /* slot reused by another monster */
    t.last_vz = 0; z = 500; num = fall(&t, 500, &z, 10, 4); num++;
    CHECK(!step(&t, true, num - 1, num, num - 1, true, false, false, z, z, 100, NULL), "slot reuse: no landing");

    /* clock/rate change between the two frames */
    t.last_vz = 0; z = 500; num = fall(&t, 700, &z, 60, 12); num++;
    CHECK(!step(&t, true, num - 1, num, num - 1, false, false, true, z, z, 100, NULL), "rate change: no landing");

    /* invalid previous frame */
    t.last_vz = 0; z = 500; num = fall(&t, 800, &z, 10, 4); num++;
    CHECK(!step(&t, false, num - 1, num, num - 1, true, false, true, z, z, 100, NULL), "invalid oldframe: no landing");

    if (fails) { printf("AVFX landing pair contract: %d failure(s)\n", fails); return 1; }
    printf("PASS: AVFX landing velocity only from valid consecutive pairs (10 Hz x10, 60 Hz pairs); "
           "re-entry, dropped frame, teleport, reuse and rate change never fake a landing\n");
    return 0;
}
'''


def helper_text() -> str:
    s = (ROOT / 'src/client/avfx.c').read_text(encoding='utf-8').replace('\r\n', '\n')
    start = s.index(SIG)
    brace = s.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        depth += (s[end] == '{') - (s[end] == '}')
        end += 1
    # the call site rule replicated in the harness must be the production one
    for frag in ('const bool was_falling = vz_valid && (t->last_vz < -200.0f);',
                 '&& (frame_vz > -50.0f)', 'CL_ServerTiming_PairOnOneClock()',
                 'cent->prev_serverframe', 't->last_modelindex == state->modelindex',
                 'EV_PLAYER_TELEPORT', 'EV_OTHER_TELEPORT', 'float frame_vz = 0.0f;'):
        assert frag in s, 'call site changed: ' + frag
    return s[start:end]


def build(helper: str, work: Path, tag: str):
    work.mkdir(parents=True, exist_ok=True)
    src, exe = work / f'landing_{tag}.c', work / f'landing_{tag}.exe'
    src.write_text(HARNESS.replace('@HELPER@', helper), encoding='utf-8')
    b = subprocess.run([CC, '-std=gnu11', '-O1', '-Wall', '-Wno-unused-function', str(src), '-o', str(exe), '-lm'],
                       capture_output=True, text=True, creationflags=NOWIN)
    if b.returncode:
        return 2, 'BUILD FAILED\n' + b.stdout + b.stderr
    r = subprocess.run([str(exe)], capture_output=True, text=True, creationflags=NOWIN, timeout=60)
    return r.returncode, r.stdout + r.stderr


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--red', action='store_true')
    a = ap.parse_args()
    helper = helper_text()
    code, text = build(helper, a.out, 'green')
    sys.stdout.write(text)
    if code:
        return 1
    if not a.red:
        return 0
    cond = ('    if (!oldframe_valid || oldframe_number != frame_number - 1 ||\n'
            '        prev_serverframe != frame_number - 1 || !one_clock || teleport ||\n'
            '        !same_model || pair_ms <= 0)\n')
    if helper.count(cond) != 1:
        print('RED anchor missing')
        return 1
    c, t = build(helper.replace(cond, '    if (pair_ms <= 0)\n'), a.out, 'red')
    print('RED caught: validity condition removed' if c else 'RED MISSED: validity condition removed')
    if not c:
        return 1
    print('PASS: controlled RED 1/1 caught')
    return 0


if __name__ == '__main__':
    sys.exit(main())
