"""Compile the production console span classifier with real legacy/UTF8 decoding."""
import argparse
from pathlib import Path
import shutil
import subprocess
from check_legacy_text_rendering import extract
from check_console_alt_font import function

ROOT = Path(__file__).resolve().parents[1]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--out', required=True, type=Path)
    args = ap.parse_args()
    source = (ROOT / 'src/client/console.c').read_text(encoding='utf-8')
    c = r'''
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
typedef unsigned char byte;
#define MAXPRINTMSG 4096
#define MAX_CLIENT_NAME 16
#define q_countof(x) (sizeof(x)/sizeof((x)[0]))
#include "legacy_text.h"
'''
    c += extract(source, 'con_cp_to_cp1251') + '\n'
    c += extract(source, 'Con_ConsumeDisplayByte') + '\n'
    c += r'''
#include "console_style.h"
#define MakeColor(r,g,b,a) ((uint32_t)(r)|((uint32_t)(g)<<8)|((uint32_t)(b)<<16)|((uint32_t)(a)<<24))
static int fill_count,fill_x,fill_y,fill_w,fill_h;
static uint32_t fill_color;
static int Con_FontW(void){return 8;}
static int Con_FontH(void){return 12;}
static void R_DrawFill32(int x,int y,int w,int h,uint32_t color){
 fill_count++;fill_x=x;fill_y=y;fill_w=w;fill_h=h;fill_color=color;
}
'''
    c += function(source, 'static void Con_DrawChatBackground(') + '\n'
    c += r'''
static byte styles[MAXPRINTMSG];
static int failures, checks;
static const char *names[]={"Purri", "David", "q", "shooter", "shooter272", "[sYnth]P!o", "Игрок"};
static void check(bool ok,const char *label){checks++;if(!ok){failures++;printf("FAIL %s\n",label);}}
static void run(const char *s,bool server,bool chat){
 char saved[MAXPRINTMSG];strcpy(saved,s);
 ConStyle_Build(s,server,chat,names,q_countof(names),NULL,styles);
 check(!strcmp(s,saved),"input bytes unchanged");
}
static void span(const char *s,const char *part,int role){
 const char *p=strstr(s,part);check(p!=NULL,"fixture span exists");if(!p)return;
 bool ok=true;for(size_t n=p-s;n<(size_t)(p-s)+strlen(part);n++)if(styles[n]!=role)ok=false;
 check(ok,part);
}
int main(void){
 const char *s="Purri: hello David! Привет!\n";run(s,true,true);
 span(s,"Purri",CON_STYLE_CHAT_NAME);span(s,": hello David! Привет!",CON_STYLE_CHAT);
 s="\xd0\xf5\xf2\xf2\xe9: green author, green message";run(s,true,true);
 check(styles[0]==CON_STYLE_CHAT_NAME && styles[4]==CON_STYLE_CHAT_NAME && styles[5]==CON_STYLE_CHAT,"authored green sender normalized only for matching");
 s="(Purri): team message";run(s,true,true);span(s,"Purri",CON_STYLE_CHAT_NAME);span(s,"): team message",CON_STYLE_CHAT);
 s="Observer: hello";run(s,true,true);span(s,"Observer",CON_STYLE_CHAT_NAME);span(s,": hello",CON_STYLE_CHAT);
 s="Observer: Purri: this is quoted text";run(s,true,true);span(s,"Observer",CON_STYLE_CHAT_NAME);span(s,"Purri: this is quoted text",CON_STYLE_CHAT);
 s="Игрок: русский текст David";run(s,true,true);span(s,"Игрок",CON_STYLE_CHAT_NAME);span(s,"русский текст David",CON_STYLE_CHAT);
 s="shooter272 was railed by [sYnth]P!o's railgun";run(s,true,false);
 span(s,"shooter272",CON_STYLE_EVENT_NAME);span(s,"[sYnth]P!o",CON_STYLE_EVENT_NAME);span(s," was railed by ",CON_STYLE_BODY);span(s,"'s railgun",CON_STYLE_BODY);
 s="\xd0\xf5\xf2\xf2\xe9 was killed by Игрок";run(s,true,false);
 check(styles[0]==CON_STYLE_EVENT_NAME && styles[5]==CON_STYLE_BODY,"system nickname role replaces authored tint");span(s,"Игрок",CON_STYLE_EVENT_NAME);
 s="quakeshooter272extra";run(s,true,false);span(s,s,CON_STYLE_INHERIT);
 s="NewPlayer entered the game";run(s,true,false);span(s,"NewPlayer",CON_STYLE_EVENT_NAME);span(s," entered the game",CON_STYLE_BODY);
 s="time: unknown entered the game";run(s,true,false);span(s,s,CON_STYLE_INHERIT);
 s="Shader prewarm: ready";run(s,false,false);span(s,s,CON_STYLE_INHERIT);
 run(s,true,false);span(s,s,CON_STYLE_INHERIT);
 s="Purri: Shader prewarm: not a system event";run(s,true,true);span(s,"Shader prewarm:",CON_STYLE_CHAT);
 s="Voice: connected";run(s,false,false);span(s,s,CON_STYLE_INHERIT);
 s="[avfx_jobs] 4 workers";run(s,false,false);span(s,s,CON_STYLE_INHERIT);
 print_metadata_t meta={PRINT_CATEGORY_ENGINE,strlen("renamed:")};
 s="renamed: shader details";ConStyle_Build(s,false,false,names,q_countof(names),&meta,styles);
 span(s,"renamed:",CON_STYLE_ENGINE);span(s," shader details",CON_STYLE_INHERIT);
 meta.category=PRINT_CATEGORY_STATUS;
 ConStyle_Build(s,false,false,names,q_countof(names),&meta,styles);
 span(s,"renamed:",CON_STYLE_STATUS);span(s," shader details",CON_STYLE_INHERIT);
 s="Purri: renamed: in chat";ConStyle_Build(s,true,true,names,q_countof(names),&meta,styles);
 span(s,"Purri",CON_STYLE_CHAT_NAME);span(s,"renamed:",CON_STYLE_CHAT);
 s="unrelated";meta.prefix_bytes=99999;
 ConStyle_Build(s,false,false,names,q_countof(names),&meta,styles);span(s,s,CON_STYLE_STATUS);
 ConStyle_Build(s,true,false,names,q_countof(names),&meta,styles);span(s,s,CON_STYLE_INHERIT);
 s="12:34:56 127.0.0.1:27910";run(s,false,false);span(s,s,CON_STYLE_INHERIT);
 s="Purri was railed by David";run(s,false,false);span(s,s,CON_STYLE_INHERIT);
 s="Green map title";run(s,false,true);span(s,s,CON_STYLE_INHERIT);
 char large[MAXPRINTMSG+512];memset(large,'x',sizeof(large)-1);large[sizeof(large)-1]=0;
 run("plain",true,false);ConStyle_Build(large,true,true,names,q_countof(names),NULL,styles);
 check(styles[MAXPRINTMSG-1]==CON_STYLE_CHAT,"bounded styling of long input");
 byte bg[16]={0};
 Con_DrawChatBackground(10,20,8,"ordinary",bg,1);
 check(fill_count==0,"system lines have no backdrop");
 memset(bg,CON_STYLE_BACKDROP,sizeof(bg));
 Con_DrawChatBackground(10,20,8,"Nick: Hi",bg,1);
 check(fill_count==1 && fill_x==8 && fill_y==20 && fill_w==68 && fill_h==12,"full chat including nick has one bounded band");
 check(fill_color==MakeColor(72,80,90,255),"neutral gray, full con_alpha");
 fill_count=0;Con_DrawChatBackground(10,20,8,"Nick: Hi",bg,0);
 check(fill_count==0,"con_alpha zero removes backdrop");
 Con_DrawChatBackground(10,20,8,"Nick: Hi",bg,0.5f);
 check((fill_color>>24)==127,"half con_alpha means half opacity");
 Con_DrawChatBackground(10,20,8,"Nick: Hi",bg,0.25f);
 check((fill_color>>24)==63,"notify fade multiplies backdrop opacity");
 Con_DrawChatBackground(10,20,4,"continued",bg,1);
 check(fill_w==36,"wrapped continuation clipped to visible columns");
 fill_count=0;Con_DrawChatBackground(10,20,8,"",bg,1);
 check(fill_count==0,"empty row never painted");
 printf("Console semantic styles: %d checks, %d failures\n",checks,failures);return failures?1:0;
}
'''
    args.out.mkdir(parents=True, exist_ok=True)
    path = args.out / 'console-styles.c'
    path.write_text(c, encoding='utf-8')
    exe = args.out / 'console-styles.exe'
    cc = shutil.which('gcc') or shutil.which('clang')
    if not cc:
        raise RuntimeError('C compiler required')
    subprocess.run([cc, '-std=c11', '-O2', '-I', str(ROOT / 'src/client'), '-I', str(ROOT / 'inc'), str(path), '-o', str(exe)], check=True)
    result = subprocess.run([str(exe)], capture_output=True, text=True, encoding='utf-8')
    (args.out / 'result.txt').write_text(result.stdout + result.stderr, encoding='utf-8')
    print(result.stdout, end='')
    if result.returncode:
        return result.returncode
    from check_console_print_metadata import run_checks
    return run_checks(args.out / "metadata")


if __name__ == '__main__':
    raise SystemExit(main())
