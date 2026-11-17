/* Real libcurl + local HTTP fixture, isolated in-memory filesystem with
 * explicit write/close/replace fault injection. Never touches user files. */
#include "../src/client/q2servers_cache.c"
#include <assert.h>
#include <windows.h>
static char disk[49152], temp[49152];
static int disk_len,temp_len,fault,replacements,readonly;
static cvar_t timeout_cv={.integer=1}, version_cv={.string="Q2PRO-X-cache-test"}, debug_cv;
cvar_t *com_version=&version_cv,*developer=&debug_cv;
cvar_t *Cvar_Get(const char *n,const char *v,int f) {(void)n;(void)v;(void)f;return &timeout_cv;}
int Cvar_VariableInteger(const char *n) { return !strcmp(n,"q2prox_config_readonly")?readonly:!strcmp(n,"cl_http_blocking_timeout")?15:0; }
const char *Cvar_VariableString(const char *n) {(void)n;return "";}
void *Z_Malloc(size_t n) {return malloc(n);}
void Z_Free(void *p) {free(p);}
size_t Q_snprintf(char *s,size_t n,const char *fmt,...) {va_list a;va_start(a,fmt);int k=vsnprintf(s,n,fmt,a);va_end(a);return k;}
void Com_LPrintf(print_type_t t,const char *fmt,...) {(void)t;(void)fmt;}
int64_t FS_OpenFile(const char *name,qhandle_t *f,unsigned flags)
{
    assert(flags&FS_PATH_BASE);
    if((flags&FS_MODE_MASK)==FS_MODE_WRITE) {assert(!strcmp(name,CACHE_TEMP));*f=2;temp_len=0;return fault==1?-1:0;}
    assert(!strcmp(name,CACHE_FILE));*f=1;return disk_len?disk_len:-1;
}
int FS_Read(void *buf,size_t n,qhandle_t f) {assert(f==1);memcpy(buf,disk,n);return n;}
int FS_Write(const void *buf,size_t n,qhandle_t f) {assert(f==2);memcpy(temp,buf,n);temp_len=n;return fault==2?-1:(int)n;}
int FS_CloseFile(qhandle_t f) {return f==2 && fault==3?-1:0;}
int FS_ReplaceFileEx(const char *from,const char *to,unsigned flags)
{
    assert(!strcmp(from,CACHE_TEMP) && !strcmp(to,CACHE_FILE) && flags==FS_PATH_BASE);
    if(fault==4)return -1;
    memcpy(disk,temp,temp_len);disk_len=temp_len;replacements++;return 0;
}
static int fetch(const char *base,const char *route)
{
    char url[512];snprintf(url,sizeof(url),"%s/%s",base,route);Q2SC_Start(url);
    DWORD start=GetTickCount();const q2sc_address_t *list=NULL;int n;
    do {n=Q2SC_Poll(&list);if(n<0)Sleep(2);assert(GetTickCount()-start<6000);}while(n<0);
    return n;
}
int main(int argc,char **argv)
{
    assert(argc==2);curl_global_init(CURL_GLOBAL_DEFAULT);
    const char *old="{\"version\":1,\"source\":\"q2servers.com\",\"saved\":1,\"servers\":[\"9.9.9.9:27910\"]}";
    disk_len=strlen(old);memcpy(disk,old,disk_len);
    const char *bad[]={"empty","html","truncated","error","timeout"};
    for(unsigned i=0;i<sizeof(bad)/sizeof(*bad);i++) {
        assert(fetch(argv[1],bad[i])==1 && Q2SC_UsingCache());
        assert(replacements==0 && disk_len==(int)strlen(old) && !memcmp(disk,old,disk_len));
    }
    for(fault=1;fault<=4;fault++) {
        assert(fetch(argv[1],"good")==2 && !Q2SC_UsingCache());
        assert(!replacements && disk_len==(int)strlen(old) && !memcmp(disk,old,disk_len));
    }
    fault=0;readonly=1;assert(fetch(argv[1],"good")==2 && !replacements);readonly=0;
    char url[512];snprintf(url,sizeof(url),"%s/good",argv[1]);Q2SC_Start(url);Q2SC_Cancel();
    const q2sc_address_t *list;assert(!Q2SC_Pending() && Q2SC_Poll(&list)==0 && !replacements);
    assert(fetch(argv[1],"good")==2 && !Q2SC_UsingCache() && replacements==1);
    q2sc_address_t parsed[Q2SC_MAX];int count;
    assert(Q2SC_JSON(disk,disk_len,parsed,&count) && count==2);
    disk_len=0;assert(fetch(argv[1],"empty")==0 && !Q2SC_UsingCache() && replacements==1);
    memcpy(disk,"not JSON",8);disk_len=8;assert(fetch(argv[1],"empty")==0 && disk_len==8);
    Q2SC_Cancel();curl_global_cleanup();
    puts("Cache transaction: HTTP failure/empty/html/truncation/timeout, cancel, readonly, write/close/replace faults preserve cache; success replaces; absent/corrupt cache rejected: PASS");
}
