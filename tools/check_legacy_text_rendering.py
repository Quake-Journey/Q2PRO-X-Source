#!/usr/bin/env python3
"""Execute the real console/HUD decode and font-routing seams (no GL context).

Generated C/executable live only in the caller's owned evidence directory.
The compatibility branches allow the same tests to prove RED on the old tree.
"""
import argparse
from pathlib import Path
import re
import shutil
import subprocess
import sys


def extract(text, name):
    match = re.search(r'^(?:static )?(?:int|bool) ' + name + r'\([^;]*?\)\s*\{', text, re.M)
    if not match:
        raise RuntimeError('missing production seam: ' + name)
    start = text.index('{', match.start())
    masked = re.sub(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
                    lambda m: ' ' * len(m.group()), text, flags=re.S)
    depth = 0
    for end in range(start, len(text)):
        depth += (masked[end] == '{') - (masked[end] == '}')
        if depth == 0:
            return text[match.start():end+1]
    raise RuntimeError('unterminated seam: ' + name)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--root', type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    src = args.root / 'src/client'
    console = (src/'console.c').read_text(encoding='utf-8')
    screen = (src/'screen.c').read_text(encoding='utf-8')
    code = r'''
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
typedef unsigned char byte;
typedef int qhandle_t;
#define CON_GLYPH_CP1251 1
#define UI_ALTCOLOR 1
#define UI_XORCOLOR 2
#define UI_IGNORECOLOR 4
#define UI_CONSOLE_BOLD 8
enum { STOCK=1, RUSSIAN=2, MODERN=3 };
static bool modern_enabled=true;
static int seen_b,seen_f,seen_w,seen_h,seen_flags,failures,checks;
static int Con_FontW(void) { return 8; }
static int Con_FontH(void) { return modern_enabled?12:8; }
static bool ConFont_ModernEnabled(void) { return modern_enabled; }
static int Con_FontDrawByte(int x,int y,int flags,int b) {
    seen_b=b;seen_f=MODERN;seen_w=8;seen_h=12;seen_flags=flags;return 8;
}
static void R_DrawChar(int x,int y,int flags,int b,int f) {
    if(flags&UI_ALTCOLOR)b|=128;
    if(flags&UI_XORCOLOR)b^=128;
    seen_b=b;seen_f=f;seen_w=8;seen_h=8;
}
/* Production stretch intentionally ignores flags. Callers must resolve them. */
static void R_DrawCharStretch(int x,int y,int w,int h,int flags,int b,int f) {
    seen_b=b;seen_f=f;seen_w=w;seen_h=h;
}
static void R_DrawStretchPicUV(float x,float y,float w,float h,float u,float v,float u2,float v2,int f) {
    seen_b=(int)(u*16)+(int)(v*16)*16;seen_f=f;seen_w=w;seen_h=h;
}
static void check(bool ok,const char *label) {
    checks++; if(!ok){failures++;printf("FAIL %s\n",label);}
}
'''
    new_cursor = 'q2px_text_cursor_t *cursor' in console
    if new_cursor:
        code += '\n#include "legacy_text.h"\n'
    else:
        code += '\ntypedef struct { int unused; } q2px_text_cursor_t;\n'
    for text, names in [(console,['con_cp_to_cp1251','Con_ConsumeDisplayByte','con_draw_string_dual']),
                        (screen,['scr_cp_to_cp1251','scr_utf8_step_limited'])]:
        for name in names:
            code += '\n' + extract(text, name) + '\n'
    code += '''
static int console_next(const char **p,bool *ru,q2px_text_cursor_t *cursor) {
    return Con_ConsumeDisplayByte(p,true,ru''' + (',cursor' if new_cursor else '') + ''');
}
static bool hud_next(const char **p,size_t *left,byte *b,int *f,q2px_text_cursor_t *cursor) {
    return scr_utf8_step_limited(p,left,b,f,STOCK,RUSSIAN''' + (',cursor' if new_cursor else '') + ''');
}
'''
    code += r'''
static void decode_case(const char *label,const byte *input,size_t len,
                        const byte *want,const byte *origins,size_t count) {
    char buf[512]; memcpy(buf,input,len);buf[len]=0;
    const char *p=buf;size_t left=len,n=0;byte b=0;int f=0;
    q2px_text_cursor_t cursor={0};
    bool ok=true;
    while(left && *p) {
        const char *old=p;
        if(!hud_next(&p,&left,&b,&f,&cursor)){ok=false;break;}
        if(n>=count || b!=want[n] || f!=(origins[n]?RUSSIAN:STOCK))ok=false;
        if(p<=old || p>buf+len){ok=false;break;}
        n++;
    }
    check(ok && n==count,label);
    p=buf;n=0;ok=true;memset(&cursor,0,sizeof(cursor));
    while(*p) {
        const char *old=p;bool ru=false;
        int out=console_next(&p,&ru,&cursor);
        if(n>=count || out!=want[n] || ru!=(origins[n]!=0))ok=false;
        if(p<=old || p>buf+len){ok=false;break;}
        n++;
    }
    check(ok && n==count,label);
}
static void raw_case(const char *label,const byte *s,size_t len) {
    byte origins[512]={0};decode_case(label,s,len,s,origins,len);
}
int main(void) {
    byte q2[]={0xD1,0xB2};raw_case("green Q2 stays two stock cells",q2,2);
    byte address[80]; const char *pg="Q2.PlayGround.ru:27911";
    for(size_t i=0;i<strlen(pg);i++)address[i]=(byte)pg[i]|128;
    raw_case("full captured PG green address",address,strlen(pg));
    byte nick[]={0x90,0xD0,0xB0,0xD1,0x91};
    raw_case("legacy framed nick must not decode a valid UTF8 island",nick,sizeof(nick));
    byte tail[]={0xD0,0xB0,0xFF};
    raw_case("legacy trailing byte invalidates whole high-bit run",tail,sizeof(tail));
    byte overlong[]={0xE0,0x90,0xAF};raw_case("overlong Cyrillic is not UTF8",overlong,3);
    byte unsupported[]={0xF0,0x9F,0x98,0x80};raw_case("unmapped run stays lossless",unsupported,4);
    byte trunc[]={0xD0};raw_case("truncated lead stays lossless",trunc,1);
    byte graphics[]={1,2,3,4,5,6,7,8,9,0x80,0x81,0x82,0x83,0x90,0x91,127,255};
    raw_case("graphic cells preserved",graphics,sizeof(graphics));
    byte russian[]={0xD0,0xAF,0xD1,0x91};byte russian_w[]={0xDF,0xB8}, russian_o[]={1,1};
    decode_case("Russian UTF8 stays Cyrillic",russian,4,russian_w,russian_o,2);
    byte mixed[]={0xD1,0xB2,' ',0xD0,0xAF};byte mixed_w[]={0xD1,0xB2,' ',0xDF},mixed_o[]={0,0,0,1};
    decode_case("legacy and Russian spans coexist",mixed,5,mixed_w,mixed_o,4);
    byte punct[]={0xE2,0x80,0x94};byte punct_w[]={0x97},punct_o[]={1};
    decode_case("Russian punctuation",punct,3,punct_w,punct_o,1);
    /* Each byte 1..255 exercises renderer routing, not a reimplementation. */
    for(int modern=0;modern<2;modern++) {
        modern_enabled=modern;
        for(int b=1;b<256;b++) {
            char s[]={(char)b,0};byte origin[]={0};
            con_draw_string_dual(0,0,0,1,s,origin,STOCK,RUSSIAN);
            bool printable=(b&127)>=32 && (b&127)<127;
            bool modern_text=modern && printable;
            check(seen_b==(modern_text?(b&127):b) && seen_f==(modern_text?MODERN:STOCK),"raw text normalized; graphic cells retain atlas/byte");
            if(modern_text)check(!!(seen_flags&UI_ALTCOLOR)==!!(b&128),"raw alternate text retains green style");
            check(seen_w==Con_FontW() && seen_h==Con_FontH(),"glyph retains console cell size");
        }
        for(int flags=UI_ALTCOLOR;flags<=UI_ALTCOLOR+UI_XORCOLOR;flags++) {
            for(int b=65;b<=193;b+=128) {
                char s[]={(char)b,0};byte origin[]={0};int expected=b;
                if(flags&UI_ALTCOLOR)expected|=128;
                if(flags&UI_XORCOLOR)expected^=128;
                con_draw_string_dual(0,0,flags,1,s,origin,STOCK,RUSSIAN);
                check(seen_b==(modern?(expected&127):expected) && seen_f==(modern?MODERN:STOCK),"alternate and XOR glyphs match Quake semantics");
                if(modern)check(!!(seen_flags&UI_ALTCOLOR)==!!(expected&128),"alternate and XOR color matches Quake semantics");
            }
        }
        char ru[]={(char)0xDF,0};byte origin[]={CON_GLYPH_CP1251};
        con_draw_string_dual(0,0,0,1,ru,origin,STOCK,RUSSIAN);
        check(seen_b==0xDF && seen_f==(modern?MODERN:RUSSIAN),"Cyrillic provenance preserved in both fonts");
    }
    /* Bounded HUD must never consume beyond the permitted byte count. */
    for(size_t limit=1;limit<sizeof(russian);limit++) {
        char s[5];memcpy(s,russian,4);s[4]=0;const char *p=s;
        size_t left=limit; q2px_text_cursor_t cursor={0};byte b;int f;
        while(left && *p)hud_next(&p,&left,&b,&f,&cursor);
        check(p==s+limit,"bounded decoder consumes no bytes past limit");
    }
    printf("Legacy text rendering: %d checks, %d failures\n",checks,failures);
    return failures?1:0;
}
'''
    args.out.mkdir(parents=True, exist_ok=True)
    cfile=args.out/'legacy_text_contract.c'
    exe=args.out/('legacy_text_contract.exe' if sys.platform=='win32' else 'legacy_text_contract')
    cfile.write_text(code,encoding='utf-8')
    cc=shutil.which('gcc') or shutil.which('clang') or shutil.which('cc')
    if not cc:
        raise RuntimeError('C compiler required for production-seam test')
    subprocess.run([cc,'-std=c99','-O0','-I',str(src),str(cfile),'-o',str(exe)],check=True)
    result=subprocess.run([str(exe)],capture_output=True,text=True)
    (args.out/'result.txt').write_text(result.stdout+result.stderr,encoding='utf-8')
    print(result.stdout,end='')
    print(result.stderr,end='',file=sys.stderr)
    return result.returncode


if __name__=='__main__':
    sys.exit(main())
