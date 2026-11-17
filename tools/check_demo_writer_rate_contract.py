#!/usr/bin/env python3
"""Q2PRO-X Beta12.1 (Codex R1): the DM2 writer keeps every representable
message and every scheduled frame at variable snapshot rates.

Compiles the PRODUCTION demo queue (the protocol-invariant copy block of
src/client/parse.c), CL_EmitDemoFrame and CL_WriteDemoMessage
(src/client/demo.c) against minimal stubs; only the frame serializer, the
sizebuf and the file write are stubbed.  Every message and frame carries a
sequence marker, the written DM2 blocks are parsed back, and the recovered
record sequence must equal the parse order exactly.

GTV (Codex R1-GTV): the production CL_GTV_WriteMessage, frame guard and
CL_GTV_Transmit feed a stateful receiver model (configstrings, frames, stream
state): one chunk per 10 Hz key frame, every message that fits kept in order,
configstrings never lost silently (the relay stops explicitly instead), only
transient messages dropped and counted.

DM2 cases: 10 Hz and 60 Hz, default 1390 and extended 4086 block sizes, six
message batches per key frame (Codex's 6 x 250 B + 200 B frame probe and
heavier mixes), messages before and after the frame inside one packet, a
single message larger than a block (counted once, warned once, the rest kept).
--red re-runs with the Beta12.1 flush removed and requires a loss.

usage: check_demo_writer_rate_contract.py --out DIR [--red]
"""
import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CC = 'gcc' if os.name == 'nt' else 'cc'
NOWIN = getattr(subprocess, 'CREATE_NO_WINDOW', 0)


def function(src: str, sig: str) -> str:
    start = src.index(sig)
    brace = src.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        depth += (src[end] == '{') - (src[end] == '}')
        end += 1
    return src[start:end]


def production():
    parse = (ROOT / 'src/client/parse.c').read_text(encoding='utf-8').replace('\r\n', '\n')
    demo = (ROOT / 'src/client/demo.c').read_text(encoding='utf-8').replace('\r\n', '\n')
    a = parse.index('        // if recording demos, copy off protocol invariant stuff')
    b = parse.index('        // if running GTV server, add current message', a)
    return dict(queue=parse[a:b],
                emit=function(demo, 'void CL_EmitDemoFrame(void)'),
                write=function(demo, 'bool CL_WriteDemoMessage(sizebuf_t *buf)'))


HARNESS = r'''
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef unsigned char byte;
typedef int qhandle_t;
typedef struct { bool overflowed; byte *data; uint32_t maxsize, cursize; } sizebuf_t;
#define UPDATE_MASK 15
#define MAX_PARSE_ENTITIES 1024
#define LittleLong(x) (x)
typedef struct { bool valid; int number; unsigned firstEntity; } server_frame_t;
static struct { server_frame_t frame, frames[16]; unsigned numEntityStates; } cl;
static struct { struct { qhandle_t recording; bool paused; int last_server_frame, frames_written,
    frames_dropped, others_dropped; sizebuf_t buffer; } demo; } cls;
static byte demo_buf[8192], msgw_buf[8192], file[1 << 20];
static size_t file_len;
static sizebuf_t msg_write;
static struct { uint32_t readcount; byte data[8192]; } msg_read;
static int warnings;
static void SZ_Write(sizebuf_t *b, const void *d, size_t n)
{ if (b->cursize + n > b->maxsize) { b->overflowed = true; return; } memcpy(b->data + b->cursize, d, n); b->cursize += (uint32_t)n; }
static void SZ_Clear(sizebuf_t *b) { b->cursize = 0; b->overflowed = false; }
static int FS_Write(const void *d, size_t n, qhandle_t f) { (void)f; memcpy(file + file_len, d, n); file_len += n; return (int)n; }
static void Com_WPrintf(const char *f, ...) { (void)f; warnings++; }
static void Com_DPrintf(const char *f, ...) { (void)f; }
static void Com_DDPrintf(const char *f, ...) { (void)f; }
static void Com_EPrintf(const char *f, ...) { (void)f; }
static const char *Q_ErrorString(int e) { (void)e; return "error"; }
static void CL_Stop_f(void) { cls.demo.recording = 0; }
static int frame_size;
static void emit_delta_frame(const server_frame_t *from, const server_frame_t *to, int fromnum, int tonum)
{   /* record: 'F', frame number of the source frame, padding */
    (void)from; (void)fromnum; (void)tonum; byte rec[4096]; memset(rec, 0, sizeof(rec));
    uint32_t n = (uint32_t)frame_size; rec[0] = 'F'; memcpy(rec + 1, &to->number, 4); memcpy(rec + 5, &n, 4); SZ_Write(&msg_write, rec, (size_t)frame_size);
}
#define FRAME_PRE   (cls.demo.frames_written)
#define FRAME_CUR   (cls.demo.frames_written + 1)

@WRITE@

@EMIT@

static void enqueue(int seq, uint32_t bytes)
{
    uint32_t readcount = 0;
    memset(msg_read.data, 0, bytes); msg_read.data[0] = 'M'; memcpy(msg_read.data + 1, &seq, 4); memcpy(msg_read.data + 5, &bytes, 4);
    msg_read.readcount = bytes;
@QUEUE@
}

/* expected parse order, recovered order */
static int expect[100000], nexpect, got[100000], ngot;
static void push(int code) { expect[nexpect++] = code; }

static int run(const char *name, int div, uint32_t maxsize, int keys, const uint32_t *pre, int npre,
               const uint32_t *post, int npost, int fsize, int expect_drop)
{
    memset(&cl, 0, sizeof(cl)); memset(&cls, 0, sizeof(cls)); file_len = 0; nexpect = ngot = 0; warnings = 0;
    cls.demo.recording = 1; cls.demo.last_server_frame = -1;
    cls.demo.buffer.data = demo_buf; cls.demo.buffer.maxsize = maxsize;
    msg_write.data = msgw_buf; msg_write.maxsize = sizeof(msgw_buf); frame_size = fsize;
    int seq = 0, number = 100;
    for (int k = 0; k < keys; k++) {
        for (int p = 1; p <= div; p++) {
            int key = (p == div);
            number++;
            cl.frame.valid = true; cl.frame.number = number;
            cl.frames[number & UPDATE_MASK] = cl.frame;
            for (int i = 0; i < npre; i++) { if (pre[i] < maxsize) push(seq); enqueue(seq++, pre[i]); }
            if (key) { push(-number); CL_EmitDemoFrame(); }          /* CL_DeltaFrame at CL_FRAMESYNC */
            for (int i = 0; i < npost; i++) { if (post[i] < maxsize) push(seq); enqueue(seq++, post[i]); }
            if (key) CL_WriteDemoMessage(&cls.demo.buffer);          /* end of packet at CL_FRAMESYNC */
        }
    }
    CL_WriteDemoMessage(&cls.demo.buffer);
    /* parse the DM2 blocks back */
    size_t pos = 0; int blocks = 0, maxblock = 0;
    while (pos + 4 <= file_len) {
        uint32_t len; memcpy(&len, file + pos, 4); pos += 4;
        if ((int)len > maxblock) maxblock = (int)len;
        size_t end = pos + len; blocks++;
        while (pos < end) {
            int v; uint32_t rl;
            if (pos + 9 > end || (file[pos] != 'M' && file[pos] != 'F')) { got[ngot++] = 999999; break; }
            memcpy(&v, file + pos + 1, 4); memcpy(&rl, file + pos + 5, 4);
            got[ngot++] = file[pos] == 'M' ? v : -v;
            if (rl < 9 || pos + rl > end) { got[ngot++] = 999998; break; }
            pos += rl;
        }
    }
    int ok = (ngot == nexpect) && !memcmp(got, expect, sizeof(int) * (size_t)nexpect)
          && maxblock <= (int)maxsize && cls.demo.frames_dropped == 0
          && cls.demo.frames_written == keys && cls.demo.others_dropped == expect_drop
          && warnings == (expect_drop ? 1 : 0);
    printf("%s %s: div %d block %u keys %d -> blocks %d (max %d B), frames %d, frames_dropped %d, "
           "messages_dropped %d, records %d/%d, warnings %d\n", ok ? "PASS" : "FAIL", name, div, maxsize, keys,
           blocks, maxblock, cls.demo.frames_written, cls.demo.frames_dropped, cls.demo.others_dropped,
           ngot, nexpect, warnings);
    return ok ? 0 : 1;
}

int main(void)
{
    static const uint32_t six250[] = { 250 }, none[] = { 0 }, heavy[] = { 700, 180 }, post1[] = { 120 },
                          big[] = { 1500, 200 }, ext[] = { 1500, 900 };
    int f = 0;
    /* Codex's probe: 6 x 250 B per key frame + a 200 B frame */
    f += run("codex-probe-10hz", 1, 1390, 12, six250, 1, none, 0, 200, 0);
    f += run("codex-probe-60hz", 6, 1390, 12, six250, 1, none, 0, 200, 0);
    /* heavier traffic, messages before and after the frame */
    f += run("heavy-60hz-1390", 6, 1390, 20, heavy, 2, post1, 1, 900, 0);
    f += run("heavy-10hz-1390", 1, 1390, 20, heavy, 2, post1, 1, 400, 0);
    f += run("heavy-60hz-4086", 6, 4086, 20, ext, 2, post1, 1, 2500, 0);
    /* one message larger than a whole block: counted once, warned once */
    f += run("oversized-60hz-1390", 6, 1390, 2, big, 2, none, 0, 300, 12);
    if (f) { printf("demo writer contract: %d case(s) failed\n", f); return 1; }
    printf("PASS: DM2 writer keeps every representable message and every key frame at 10/60 Hz, 1390/4086 B blocks\n");
    return 0;
}
'''

# exact Beta12.1 seams removed for the controlled RED
RED_QUEUE = ('            if (cls.demo.buffer.cursize &&\n'
             '                cls.demo.buffer.cursize + len >= cls.demo.buffer.maxsize)\n'
             '                CL_WriteDemoMessage(&cls.demo.buffer);\n')
RED_EMIT = ('    if (!msg_write.overflowed && cls.demo.buffer.cursize &&\n'
            '        cls.demo.buffer.cursize + msg_write.cursize > cls.demo.buffer.maxsize &&\n'
            '        (!CL_WriteDemoMessage(&cls.demo.buffer) || !cls.demo.recording)) {\n'
            '        SZ_Clear(&msg_write);\n        return;\n    }\n')


def build(parts: dict, work: Path, tag: str):
    work.mkdir(parents=True, exist_ok=True)
    code = HARNESS.replace('@WRITE@', parts['write']).replace('@EMIT@', parts['emit']).replace('@QUEUE@', parts['queue'])
    src = work / f'demo_writer_{tag}.c'
    exe = work / f'demo_writer_{tag}.exe'
    src.write_text(code, encoding='utf-8')
    b = subprocess.run([CC, '-std=gnu11', '-O1', '-Wall', '-Wno-unused-function', '-Wno-format', str(src), '-o', str(exe)],
                       capture_output=True, text=True, creationflags=NOWIN)
    if b.returncode:
        return 2, 'BUILD FAILED\n' + b.stdout + b.stderr
    r = subprocess.run([str(exe)], capture_output=True, text=True, creationflags=NOWIN, timeout=60)
    return r.returncode, r.stdout + r.stderr


GTV_HARNESS = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef unsigned char byte;
typedef struct { bool overflowed; byte *data; uint32_t maxsize, cursize; } sizebuf_t;
enum { ca_disconnected = 1, ca_active = 7 };
enum { svc_layout = 4, svc_sound = 9, svc_print = 10, svc_stufftext = 11, svc_configstring = 13 };
enum { mvd_configstring = 3, mvd_unicast = 6, mvd_multicast_all = 10, mvd_print = 18, op_frame = 0x7f };
enum { GTS_STREAM_DATA = 4 };
#define SVCMD_BITS 5
#define MAX_MSGLEN 0x8000
#define CL_FRAMESYNC 1
#define WL16(p, v) ((p)[0] = (byte)((v) & 255), (p)[1] = (byte)((v) >> 8))
static struct { int state; struct { int state; sizebuf_t message; int stream; } gtv; } cls;
static struct { int clientNum; } cl;
static byte gtv_buf[MAX_MSGLEN], mw_buf[MAX_MSGLEN];
static sizebuf_t msg_write;
static int warnings;
static const char *stop_reason;
static void SZ_Write(sizebuf_t *b, const void *d, size_t n)
{ if (b->cursize + n > b->maxsize) { b->overflowed = true; return; } memcpy(b->data + b->cursize, d, n); b->cursize += (uint32_t)n; }
static void SZ_WriteByte(sizebuf_t *b, int c) { byte x = (byte)c; SZ_Write(b, &x, 1); }
static void SZ_Clear(sizebuf_t *b) { b->cursize = 0; b->overflowed = false; }
static void Com_WPrintf(const char *f, ...) { (void)f; warnings++; }
static void drop_client(const char *reason) { stop_reason = reason; cls.gtv.state = ca_disconnected; }
static void NET_UpdateStream(void *s) { (void)s; }

/* ---- the receiver: one stream chunk at a time, state kept like MVD ---- */
static char rx_cs[64][64];          /* configstring index -> text */
static int  rx_frames, rx_chunks, rx_bad;
static void write_stream(const void *data, size_t len)
{
    static byte hdr[3]; static int have_hdr;
    const byte *d = data;
    if (!have_hdr) { memcpy(hdr, d, 3); have_hdr = 1; return; }      /* header, then body */
    have_hdr = 0; rx_chunks++;
    if (hdr[2] != GTS_STREAM_DATA || (size_t)(hdr[0] | hdr[1] << 8) != len + 1) { rx_bad++; return; }
    size_t pos = 0;
    while (pos < len) {
        int op = d[pos] & 31, hi = d[pos] >> SVCMD_BITS;
        if (d[pos] == op_frame) { rx_frames++; uint32_t n; memcpy(&n, d + pos + 1, 4); pos += n; }
        else if (op == mvd_configstring) { int idx = d[pos + 1] | d[pos + 2] << 8; size_t sl = strlen((const char *)d + pos + 3);
            if (idx < 64) snprintf(rx_cs[idx], sizeof(rx_cs[idx]), "%s", (const char *)d + pos + 3); pos += 3 + sl + 1; }
        else if (op == mvd_print) { pos += 2 + strlen((const char *)d + pos + 2) + 1; }
        else if (op == mvd_multicast_all) { pos += 2 + (size_t)(d[pos + 1] | hi << 8); }
        else if (op == mvd_unicast) { pos += 3 + (size_t)(d[pos + 1] | hi << 8); }
        else { rx_bad++; return; }
    }
}

@HELPERS@
@WRITEMSG@
@TRANSMIT@

static void emit_frame(uint32_t size)
{   /* CL_GTV_EmitFrame tail: the encoded frame is in msg_write */
    memset(mw_buf, 0, size); mw_buf[0] = op_frame; memcpy(mw_buf + 1, &size, 4); msg_write.cursize = size;
    if (cls.gtv.state != ca_active) return;
@FRAMEGUARD@
    SZ_Write(&cls.gtv.message, msg_write.data, msg_write.cursize);
    SZ_Clear(&msg_write);
}

static byte pkt[MAX_MSGLEN];
static void sound(uint32_t len) { memset(pkt, 0, len); pkt[0] = svc_sound; CL_GTV_WriteMessage(pkt, len); }
static void cfg(int idx, const char *text)
{ size_t n = strlen(text); pkt[0] = svc_configstring; pkt[1] = (byte)idx; pkt[2] = 0; memcpy(pkt + 3, text, n + 1);
  CL_GTV_WriteMessage(pkt, 3 + n + 1); }
static void reset(void)
{
    memset(&cls, 0, sizeof(cls)); memset(rx_cs, 0, sizeof(rx_cs)); rx_frames = rx_chunks = rx_bad = 0;
    cls.state = ca_active; cls.gtv.state = ca_active; warnings = 0; stop_reason = NULL;
    cls.gtv.message.data = gtv_buf; cls.gtv.message.maxsize = sizeof(gtv_buf);
    msg_write.data = mw_buf; msg_write.maxsize = sizeof(mw_buf);
    gtv_others_dropped = 0; gtv_queue_has_state = false;
}
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)
static void fill_sound_to(uint32_t target)
{   /* bounded: a mutated writer that stops queueing must not hang the fixture */
    for (int guard = 0; guard < 64 && cls.gtv.message.cursize + 1000 + 2 <= target; guard++) {
        uint32_t before = cls.gtv.message.cursize;
        sound(1000);
        if (cls.gtv.message.cursize == before) return;
    }
    if (target > cls.gtv.message.cursize + 2) sound(target - cls.gtv.message.cursize - 2);
}

int main(void)
{
    /* A. Codex fit case: 24570 B queued + 7 B configstring + 2000 B frame fits 32 KiB */
    reset(); fill_sound_to(24570); cfg(32, "new"); emit_frame(2000); CL_GTV_Transmit();
    CHECK(!strcmp(rx_cs[32], "new") && gtv_others_dropped == 0 && cls.gtv.state == ca_active && rx_frames == 1,
          "A fit: configstring kept (%s), drops %u, active %d", rx_cs[32], gtv_others_dropped, cls.gtv.state == ca_active);
    /* B. near the former 8 KiB reserve boundary, small frame */
    reset(); fill_sound_to(MAX_MSGLEN - 8192 - 2); cfg(33, "near"); emit_frame(1000); CL_GTV_Transmit();
    CHECK(!strcmp(rx_cs[33], "near") && cls.gtv.state == ca_active, "B near boundary: kept");
    /* C. ordered changes of one index inside one chunk */
    reset(); cfg(40, "a"); sound(300); cfg(40, "bb"); cfg(40, "ccc"); emit_frame(500); CL_GTV_Transmit();
    CHECK(!strcmp(rx_cs[40], "ccc") && rx_bad == 0, "C ordered: receiver ends with the last text (%s)", rx_cs[40]);
    /* D. queued configstring + a frame that does not fit: explicit stop, nothing silently cleared */
    reset(); fill_sound_to(20000); cfg(34, "lost?"); emit_frame(15000); CL_GTV_Transmit();
    CHECK(cls.gtv.state != ca_active && stop_reason && strstr(stop_reason, "frame and queued state") && rx_chunks == 0,
          "D frame overflow with state: stream stopped explicitly (%s)", stop_reason ? stop_reason : "none");
    /* E. a configstring that does not fit itself: explicit stop */
    reset(); fill_sound_to(MAX_MSGLEN - 4); cfg(35, "does-not-fit"); emit_frame(100);
    CHECK(cls.gtv.state != ca_active && stop_reason && strstr(stop_reason, "persistent state"),
          "E configstring overflow: stream stopped explicitly (%s)", stop_reason ? stop_reason : "none");
    /* F. transient overload only: counted drops, frame kept, stream active */
    reset(); for (int i = 0; i < 40; i++) sound(1000); emit_frame(600); CL_GTV_Transmit();
    CHECK(gtv_others_dropped > 0 && warnings == 1 && rx_frames == 1 && cls.gtv.state == ca_active && rx_bad == 0,
          "F transient overload: dropped %u, frame kept, active", gtv_others_dropped);
    /* G. transient-only queue + a large frame after a chunk that carried state */
    reset(); cfg(36, "earlier"); emit_frame(500); CL_GTV_Transmit();
    fill_sound_to(25000); emit_frame(12000); CL_GTV_Transmit();
    CHECK(cls.gtv.state == ca_active && rx_frames == 2 && !strcmp(rx_cs[36], "earlier"),
          "G transient queue gives way to the frame; earlier state kept; active %d", cls.gtv.state == ca_active);
    /* H. normal 10 Hz and 60 Hz traffic */
    for (int div = 1; div <= 6; div += 5) {
        reset();
        for (int k = 0; k < 10; k++) { for (int p = 0; p < div; p++) { sound(60); sound(40); if (p == 0) cfg(41 + (k % 4), "v"); }
            emit_frame(1500); CL_GTV_Transmit(); }
        CHECK(gtv_others_dropped == 0 && rx_frames == 10 && rx_chunks == 10 && cls.gtv.state == ca_active && rx_bad == 0
              && !strcmp(rx_cs[44], "v"), "H %d Hz: nothing dropped, one chunk per key frame", div * 10);
    }
    if (fails) { printf("GTV chunk contract: %d failure(s)\n", fails); return 1; }
    printf("PASS: GTV keeps one chunk per 10 Hz key frame, keeps every message that fits and every configstring "
           "in order, stops the relay explicitly when state can not fit, drops only transient messages\n");
    return 0;
}
"""


def gtv_parts():
    g = (ROOT / 'src/client/gtv.c').read_text(encoding='utf-8').replace('\r\n', '\n')
    a = g.index('static unsigned gtv_others_dropped;')
    b = g.index('static void build_gamestate(void)', a)
    fa = g.index('    if (cls.gtv.message.cursize + msg_write.cursize > cls.gtv.message.maxsize) {')
    fb = g.index('    SZ_Write(&cls.gtv.message, msg_write.data, msg_write.cursize);', fa)
    return dict(helpers=g[a:b],
                writemsg=function(g, 'void CL_GTV_WriteMessage(const byte *data, size_t len)'),
                transmit=function(g, 'void CL_GTV_Transmit(void)'),
                frameguard=g[fa:fb])


def build_gtv(parts: dict, work: Path, tag: str):
    work.mkdir(parents=True, exist_ok=True)
    code = GTV_HARNESS
    for key in ('helpers', 'writemsg', 'transmit', 'frameguard'):
        code = code.replace('@' + key.upper() + '@', parts[key])
    src = work / f'gtv_chunk_{tag}.c'
    exe = work / f'gtv_chunk_{tag}.exe'
    src.write_text(code, encoding='utf-8')
    b = subprocess.run([CC, '-std=gnu11', '-O1', '-Wall', '-Wno-unused-function', '-Wno-format', str(src), '-o', str(exe)],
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
    parts = production()
    code, text = build(parts, a.out, 'green')
    sys.stdout.write(text)
    gparts = gtv_parts()
    gcode, gtext = build_gtv(gparts, a.out, 'green')
    sys.stdout.write(gtext)
    if code or gcode:
        return 1
    if not a.red:
        return 0
    bad = 0
    for name, key, seam in (('queue flush removed', 'queue', RED_QUEUE), ('frame flush removed', 'emit', RED_EMIT)):
        mutated = dict(parts)
        if mutated[key].count(seam) != 1:
            print(f'RED anchor missing: {name}')
            bad += 1
            continue
        mutated[key] = mutated[key].replace(seam, '')
        c, t = build(mutated, a.out, re.sub(r'\W+', '_', name))
        caught = c != 0
        print(f'RED {"caught" if caught else "MISSED"}: {name}')
        bad += 0 if caught else 1
    for name, key, seam, repl in (
            ('GTV fixed 8 KiB reserve restored', 'writemsg',
             '        if (cls.gtv.message.cursize + need > cls.gtv.message.maxsize) {',
             '        if (cls.gtv.message.cursize + need > cls.gtv.message.maxsize - 8192) {'),
            ('GTV frame guard clears queued state', 'frameguard',
             '        if (gtv_queue_has_state || msg_write.cursize > cls.gtv.message.maxsize) {', '        if (0) {'),
            ('GTV configstring dropped instead of stopping', 'writemsg',
             '                drop_client("stream overflowed: persistent state lost at the negotiated update rate");\n',
             '                gtv_drop_message(len);\n'),
            ('GTV state flag not reset after transmit', 'transmit',
             '    gtv_queue_has_state = false;     /* Beta12.1: the chunk left */\n', '')):
        mutated = dict(gparts)
        if mutated[key].count(seam) != 1:
            print(f'RED anchor missing: {name}')
            bad += 1
            continue
        mutated[key] = mutated[key].replace(seam, repl)
        c, t = build_gtv(mutated, a.out, re.sub(r'\W+', '_', name))
        caught = c != 0
        print(f'RED {"caught" if caught else "MISSED"}: {name}')
        bad += 0 if caught else 1
    if bad:
        return 1
    print('PASS: controlled RED 6/6 caught')
    return 0


if __name__ == '__main__':
    sys.exit(main())
