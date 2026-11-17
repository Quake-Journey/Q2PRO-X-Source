"""Exercise the production common print path, including metadata and routing."""
from pathlib import Path
import re
import shutil
import subprocess
from check_console_alt_font import function

ROOT = Path(__file__).resolve().parents[1]


def run_checks(out):
    source = (ROOT / 'src/common/common.c').read_text(encoding='utf-8')
    shared = (ROOT / 'inc/shared/shared.h').read_text(encoding='utf-8')
    enum = re.search(r'typedef enum \{\s*PRINT_ALL,.*?\} print_type_t;', shared, re.S).group()
    c = r'''
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stdbool.h>
#include <assert.h>
#include "common/print.h"
#define MAXPRINTMSG 4096
#define USE_SYSCON 1
#define q_countof(x) (sizeof(x)/sizeof((x)[0]))
#define min(a,b) ((a)<(b)?(a):(b))
#define Q_assert(x) assert(x)
enum {COLOR_NONE,COLOR_ALT,COLOR_GREEN,COLOR_YELLOW,COLOR_RED,COLOR_CYAN};
static int com_printEntered,com_errorEntered,rd_target,com_logFile=1,color;
static char com_errorMsg[4096],redirected[4096],logged[4096],sysout[4096];
static int calls,nested;
static struct {char text[4096];print_metadata_t meta;int color;} records[32];
static size_t Q_vscnprintf(char *p,size_t size,const char *fmt,va_list args){
 int n=vsnprintf(p,size,fmt,args);return n<0?0:(size_t)n>=size?size-1:(size_t)n;
}
static void Com_SetColor(int c){color=c;}
static void Com_Redirect(const char *s,size_t n){memcpy(redirected,s,n+1);}
'''+enum+r'''
static print_type_t log_type;
static void logfile_write(print_type_t t,const char *s){log_type=t;strcpy(logged,s);}
static void console_write(print_type_t t,const char *s){(void)t;strcpy(sysout,s);}
void Com_SubsystemPrintf(print_type_t,print_subsystem_t,const char *,...);
void Com_LPrintf(print_type_t,const char *,...);
static void Con_PrintTagged(const char *s,const print_metadata_t *m){
 int n=calls++;assert(n<32);strcpy(records[n].text,s);records[n].meta=*m;records[n].color=color;
 if(nested){nested=0;Com_SubsystemPrintf(PRINT_ALL,PRINT_SUBSYSTEM_VOICE,"inner\n");}
}
'''
    for sig in ('static void Com_VLPrintf(', 'void Com_LPrintf(', 'void Com_SubsystemPrintf('):
        c += function(source, sig) + '\n'
    c += r'''
static int checks,failures;
static void check(bool ok,const char *label){checks++;if(!ok){failures++;printf("FAIL %s\n",label);}}
int main(void){
 Com_LPrintf(PRINT_ALL,"Shader prewarm: ordinary text\n");
 check(records[0].meta.category==PRINT_CATEGORY_NONE && records[0].meta.prefix_bytes==0,"plain lookalike has no subsystem metadata");
 Com_SubsystemPrintf(PRINT_ALL,PRINT_SUBSYSTEM_SHADER_PREWARM,"post-map %s -> visible prewarm\n","AVFX activation");
 check(!strcmp(records[1].text,"Shader prewarm: post-map AVFX activation -> visible prewarm\n"),"PO's activation message gets the canonical prefix");
 check(records[1].meta.category==PRINT_CATEGORY_ENGINE && records[1].meta.prefix_bytes==15,"prefix category and byte span travel together");
 check(!strcmp(logged,records[1].text) && !strcmp(sysout,logged),"one complete identical message to console and log");
 Com_SubsystemPrintf(PRINT_WARNING,PRINT_SUBSYSTEM_AVFX_SURFACE_VOLUMES,"problem %d\n",7);
 check(records[2].color==COLOR_YELLOW && color==COLOR_NONE && log_type==PRINT_WARNING,"warning severity and reset preserved");
 check(records[2].meta.category==PRINT_CATEGORY_ENGINE && records[2].meta.prefix_bytes==21,"AVFX explicit category");
 check(records[2].meta.severity==PRINT_SEVERITY_WARNING,"warning has explicit severity without parsing yellow text");
 Com_SubsystemPrintf(PRINT_ERROR,PRINT_SUBSYSTEM_VOICE,"failed\n");
 check(!strcmp(com_errorMsg,"Voice: failed") && records[3].color==COLOR_RED && log_type==PRINT_ERROR,"error capture strips only final newline and retains severity");
 check(records[3].meta.category==PRINT_CATEGORY_STATUS && records[3].meta.prefix_bytes==6,"Voice explicit category");
 check(records[3].meta.severity==PRINT_SEVERITY_ERROR,"error preserves subsystem plus severity");
 Com_SubsystemPrintf(PRINT_ALL,PRINT_SUBSYSTEM_ITEM_TIMER_AUTH,"%s\n","данные");
 check(!strcmp(records[4].text,"[it-auth] данные\n") && records[4].meta.category==PRINT_CATEGORY_STATUS,"localized body independent of metadata");
 Com_SubsystemPrintf(PRINT_ALL,PRINT_SUBSYSTEM_AVFX_JOBS,"%d worker(s) running\n",4);
 check(!strcmp(records[5].text,"[avfx_jobs] 4 worker(s) running\n") && records[5].meta.category==PRINT_CATEGORY_ENGINE,"worker message uses typed API");
 Com_SubsystemPrintf(PRINT_ALL,PRINT_SUBSYSTEM_SHADER_PREWARM,"\n");
 check(!strcmp(records[6].text,"Shader prewarm:\n"),"standalone title preserves newline without extra space");
 rd_target=1;int before=calls;
 Com_SubsystemPrintf(PRINT_ALL,PRINT_SUBSYSTEM_SHADER_PREWARM,"redirect %d\n",9);
 check(calls==before && !strcmp(redirected,"Shader prewarm: redirect 9\n"),"redirect receives plain complete text without console emission");
 rd_target=0;nested=1;before=calls;
 Com_SubsystemPrintf(PRINT_ALL,PRINT_SUBSYSTEM_SHADER_PREWARM,"outer\n");
 check(calls==before+2 && records[before].meta.category==PRINT_CATEGORY_ENGINE && records[before+1].meta.category==PRINT_CATEGORY_STATUS && !com_printEntered,"nested prints retain independent metadata and recursion accounting");
 Com_LPrintf(PRINT_ALL,"Voice: ordinary again\n");
 check(records[calls-1].meta.category==PRINT_CATEGORY_NONE && records[calls-1].meta.prefix_bytes==0,"metadata does not leak into later plain prints");
 char large[8192];memset(large,'x',sizeof(large)-1);large[sizeof(large)-1]=0;
 Com_SubsystemPrintf(PRINT_ALL,PRINT_SUBSYSTEM_SHADER_PREWARM,"%s",large);
 check(strlen(records[calls-1].text)==MAXPRINTMSG-1 && records[calls-1].meta.prefix_bytes==15,"bounded long message keeps metadata and termination");
 before=calls;com_printEntered=2;Com_LPrintf(PRINT_ALL,"blocked");com_printEntered=0;
 check(calls==before,"original recursion limit preserved");
 Com_LPrintf(PRINT_DEVELOPER,"plain debug\n");
 check(records[calls-1].meta.severity==PRINT_SEVERITY_DEBUG,"developer severity is explicit");
 Com_LPrintf(PRINT_ALL,"plain normal\n");
 check(records[calls-1].meta.severity==PRINT_SEVERITY_NORMAL,"severity never leaks to next message");
 printf("Console print metadata: %d checks, %d failures\n",checks,failures);return failures?1:0;
}
'''
    out.mkdir(parents=True, exist_ok=True)
    path = out / 'metadata.c'
    path.write_text(c, encoding='utf-8')
    exe = out / 'metadata.exe'
    cc = shutil.which('gcc') or shutil.which('clang')
    subprocess.run([cc, '-std=c11', '-O2', '-I', str(ROOT / 'inc'), str(path), '-o', str(exe)], check=True)
    r = subprocess.run([str(exe)], capture_output=True, text=True, encoding='utf-8')
    (out / 'result.txt').write_text(r.stdout+r.stderr, encoding='utf-8')
    print(r.stdout, end='')
    return r.returncode
