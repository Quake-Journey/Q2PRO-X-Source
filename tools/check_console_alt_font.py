"""Compile actual console glyph routing and font draw against a recording renderer."""
import argparse
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def function(source, name):
    start = source.index(name)
    start = source.rfind('\n', 0, start) + 1
    end = source.index('\n}', start) + 2
    return source[start:end]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--ref', help='optional historical source to reproduce the failure')
    a = ap.parse_args()
    a.out.mkdir(parents=True, exist_ok=True)
    def read(path):
        if a.ref:
            return subprocess.check_output(['git', 'show', a.ref + ':' + path], cwd=ROOT).decode('utf-8')
        return (ROOT / path).read_text(encoding='utf-8')
    src = r'''
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
typedef unsigned char byte;
typedef int qhandle_t;
typedef union { uint32_t u32; uint8_t u8[4]; } color_t;
#define UI_ALTCOLOR 1
#define UI_XORCOLOR 2
#define UI_IGNORECOLOR 4
#define UI_CONSOLE_BOLD 8
#define CON_GLYPH_CP1251 1
#define COLOR_GREEN 2
#define SF_OUT_W 8
#define SF_OUT_H 12
static uint32_t colorTable[8]={[COLOR_GREEN]=0xff00ff00u};
static bool modern=true, missing=false;
/* This contract exercises the bundled console atlas. Native font behavior
 * is covered by test_custom_font.c; model its disabled dependency here. */
enum { CUSTOM_FONT_CONSOLE };
static bool CustomFont_DrawByte(int role,float x,float y,int code,int w,int h){return false;}
static uint32_t tint=0x80776655;
static int draws;
static struct {int kind,glyph,x,y,w,h;uint32_t tint;} record;
static bool ConFont_ModernEnabled(void){return modern;}
static int Con_FontW(void){return modern ? 8 : 8;}
static int Con_FontH(void){return modern ? 12 : 8;}
static int ensure_atlas(void){return missing ? 0 : 3;}
static uint32_t R_GetColor(void){return tint;}
static void R_SetColor(uint32_t c){tint=c;}
static void R_DrawStretchPicUV(float x,float y,float w,float h,float s,float t,float s2,float t2,int atlas){
 draws++;
 record.kind=1;record.x=x;record.y=y;record.w=w;record.h=h;
 record.glyph=(int)(s*16)+(int)(t*16)*16;record.tint=tint;
}
static void R_DrawCharStretch(int x,int y,int w,int h,int flags,int glyph,int font){
 record.kind=2;record.glyph=glyph;record.x=x;record.y=y;record.w=w;record.h=h;record.tint=tint;
}
static void R_DrawChar(int x,int y,int flags,int glyph,int font){
 record.kind=3;record.glyph=glyph;record.x=x;record.y=y;record.w=record.h=8;record.tint=tint;
}
'''
    src += read('src/client/console_font_sf.inc') + '\n'
    src += function(read('src/client/console_font.c'), 'int Con_FontDrawByte(') + '\n'
    src += function(read('src/client/console.c'), 'static int con_draw_string_dual(') + '\n'
    src += read('src/client/legacy_text.h').replace('#pragma once', '') + '\n'
    src += function(read('src/client/console.c'), 'static int con_cp_to_cp1251(') + '\n'
    src += 'static struct {qhandle_t charsetImage;} con={1};\nstatic int con_ensure_ru_font(void){return 2;}\n'
    src += function(read('src/client/console.c'), 'int Con_DrawText(') + '\n'
    src += r'''
/* Exercise the actual renderer glyph tint selection, not a mock draw-char. */
#define UI_DROPSHADOW 16
#define CONCHAR_WIDTH 8
#define CONCHAR_HEIGHT 8
#define U32_ALPHA 0xff000000u
typedef int image_t;
static struct {color_t colors[2];} draw;
static struct {int integer;} shadow_value={2}, *gl_fontshadow=&shadow_value;
static uint32_t raster_color;
static float raster_s,raster_t;
static int raster_draws;
static void GL_StretchPic(int x,int y,int w,int h,float s,float t,float s2,float t2,uint32_t col,const image_t *im){
 raster_draws++;raster_color=col;raster_s=s;raster_t=t;
}
'''
    src += function(read('src/refresh/draw.c'), 'static inline void draw_char(') + '\n'
    src += r'''
static int failures;
static void check(int b,int cp,int flags,int kind,int glyph,int green){
 byte cf=cp;char text=b;uint32_t initial=tint=0x80776655u;
 int end=con_draw_string_dual(4,20,flags,1,&text,&cf,1,2);
 uint32_t expected=green ? 0x8000ff00u : initial;
 if(end!=12 || record.kind!=kind || record.glyph!=glyph ||
    (kind==1 && (record.y!=20 || record.w!=8 || record.h!=12 || record.tint!=expected)) || tint!=initial){
  printf("FAIL b=%02x cp=%d flags=%d kind=%d expected=%d glyph=%02x tint=%08x restored=%08x\n",
         b,cp,flags,record.kind,kind,record.glyph,record.tint,tint);failures++;
 }
}
int main(void){
 draw.colors[0].u32=0x80776655u;draw.colors[1].u32=0x80998877u;
 for(int upper=0;upper<2;upper++)for(int explicit=0;explicit<2;explicit++)for(int shadow=0;shadow<2;shadow++){
  int glyph=upper?0xcf:'P';raster_draws=0;
  draw_char(4,20,(explicit?UI_IGNORECOLOR:0)|(shadow?UI_DROPSHADOW:0),glyph,NULL);
  if(raster_color!=(explicit||!upper?draw.colors[0].u32:draw.colors[1].u32) ||
     raster_draws!=(shadow?3:1) || raster_s!=(glyph&15)*.0625f || raster_t!=(glyph>>4)*.0625f){
   printf("FAIL renderer tint upper=%d explicit=%d shadow=%d\n",upper,explicit,shadow);failures++;
  }
 }
 check('a',0,0,1,'a',0);
 check('a',0,UI_ALTCOLOR,1,'a',1);
 check(0xe1,0,0,1,'a',1);
 check(0xe0,1,0,1,0xe0,0); /* Cyrillic a, not alternate ASCII */
 check(0xe0,1,UI_ALTCOLOR,1,0xe0,1);
 check(0x90,0,0,2,0x90,0); /* bracket graphic remains conchars */
 check(0x80,0,0,2,0x80,0); /* progress graphic */
 check('a',0,UI_ALTCOLOR|UI_XORCOLOR,1,'a',0);
 check(0xe1,0,UI_XORCOLOR,1,'a',0);
 check('a',0,0,1,'a',0); /* tint cannot leak from green */
 check(0xe1,0,UI_IGNORECOLOR,1,'a',0); /* authored green suppressed only by explicit role */
 check(0xe0,1,UI_IGNORECOLOR,1,0xe0,0); /* same explicit tint in Cyrillic */
 draws=0;check('a',0,UI_CONSOLE_BOLD,1,'a',0);if(draws!=2)failures++;
 draws=0;check(0xe0,1,UI_CONSOLE_BOLD,1,0xe0,0);if(draws!=2)failures++;

 const struct {const char *s;int cells,last;} texts[]={
  {"Purri",5,'i'}, {"Пурри",5,0xe8}, {"QПё·",4,0xb7}, {"\xd0\xf5\xf2\xf2\xe9",5,'i'}};
 for(int i=0;i<4;i++){
  draws=0;int end=Con_DrawText(4,20,UI_IGNORECOLOR|UI_CONSOLE_BOLD,texts[i].s);
  if(end!=4+texts[i].cells*8 || draws!=texts[i].cells*2 || record.glyph!=texts[i].last ||
     record.w!=8 || record.h!=12 || record.tint!=tint){
   printf("FAIL shared console string %d\n",i);failures++;
  }
 }
 draws=0;if(Con_DrawText(4,20,0,NULL)!=4||draws)failures++;
 draws=0;if(Con_DrawText(4,20,0,"")!=4||draws)failures++;
 modern=false;draws=0;
 if(Con_DrawText(4,20,UI_IGNORECOLOR|UI_CONSOLE_BOLD,"П")!=12||draws!=2||record.h!=8||record.glyph!=0xcf)failures++;
 modern=true;missing=true;draws=0;
 if(Con_DrawText(4,20,UI_IGNORECOLOR|UI_CONSOLE_BOLD,"П")!=12||draws!=2||record.h!=12||record.glyph!=0xcf)failures++;
 missing=false;
 modern=false;check(0xe1,0,0,3,0xe1,0);
 modern=true;missing=true;check(0xe1,0,0,3,0xe1,0);
 if(!failures)puts("PASS: 16 font routing cases + 8 production renderer tint/shadow/UV cases + 8 shared console string cases");
 return failures ? 1 : 0;
}
'''
    c = a.out / 'console-alt.c'
    c.write_text(src, encoding='utf-8')
    exe = a.out / 'console-alt.exe'
    subprocess.run(['gcc', '-std=c11', '-O2', str(c), '-o', str(exe)], check=True)
    return subprocess.run([str(exe)]).returncode


if __name__ == '__main__':
    raise SystemExit(main())
