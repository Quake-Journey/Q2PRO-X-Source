#include "shared/q2px_otx_control.h"
#include <stdio.h>
#include <string.h>

static int fail(char *message,size_t size,const char *reason)
{ if(message && size) snprintf(message,size,"%s",reason);return 0; }
static int integer(const char *s,uint32_t low,uint32_t high,uint32_t *out)
{
    uint64_t n=0;
    if(!s || !*s) return 0;
    for(;*s;s++) {
        if(*s<'0' || *s>'9') return 0;
        n=n*10+(unsigned)(*s-'0'); if(n>high) return 0;
    }
    if(n<low) return 0;
    *out=(uint32_t)n; return 1;
}
static int name(const char *s,size_t size,int map)
{
    size_t n=0;
    if(!s || !*s || *s=='/' || strstr(s,"..")) return 0;
    for(;s[n];n++) {
        unsigned char c=s[n];
        if(n>=size-1 || !((c>='a'&&c<='z')||(c>='A'&&c<='Z')||
           (c>='0'&&c<='9')||c=='_'||c=='-'||(map&&c=='/'))) return 0;
    }
    return n && s[n-1]!='/';
}
static int maps(const char *text)
{
    char copy[Q2PX_OTX_MAPLIST_SIZE],previous[8][64],*p,*end;
    int n=0;
    if(!text || !memchr(text,0,sizeof(copy)) || !*text) return 0;
    strcpy(copy,text); p=copy;
    while(*p) {
        end=strchr(p,' ');if(end)*end=0;
        if(n==8 || !name(p,55,1)) return 0;
        for(int i=0;i<n;i++) if(!strcmp(previous[i],p)) return 0;
        strcpy(previous[n++],p);
        if(!end) break;
        p=end+1;if(!*p) return 0;
    }
    return n>0;
}
int Q2PX_OTX_NormalizeMaps(const char *input,char *out,size_t size)
{
    char copy[Q2PX_OTX_MAPLIST_SIZE];size_t n=0;
    if(!input || !out)return 0;
    while(*input) {
        input+=strspn(input," ,\t\r\n");if(!*input)break;
        size_t k=strcspn(input," ,\t\r\n");
        if(n+k+(n!=0)>=sizeof(copy))return 0;
        if(n)copy[n++]=' ';
        memcpy(copy+n,input,k);n+=k;input+=k;
    }
    copy[n]=0;
    if(n>=size || !maps(copy))return 0;
    memcpy(out,copy,n+1);return 1;
}
static int digit(unsigned char c)
{ return c>='0'&&c<='9' ? c-'0' : c>='a'&&c<='f' ? c-'a'+10 : -1; }
const char *Q2PX_OTX_Help(void)
{
    return "otx status | profiles | start 1..5 | stop | pause | resume | reload\n"
           "otx bot <1..5> <skill 0..200> <profile> <seed 0..4294967295>\n"
           "otx timing <warmup seconds> <join grace seconds> <human idle seconds> <match seconds>\n"
           "otx maps <map> [map ...] (up to 8) | save <slot> | load <slot>\n";
}
int Q2PX_OTX_Parse(int argc,const char *const *argv,q2px_otx_request_t *out,char *reason,size_t size)
{
    q2px_otx_request_t r={0};
    if(!out || !argv || argc<1 || argc>9) return fail(reason,size,"Use otx help for command syntax.");
    for(int i=0;i<argc;i++) if(!argv[i]) return fail(reason,size,"Missing argument.");
    const char *cmd=argv[0];
    if(argc==1) {
        if(!strcmp(cmd,"status")) r.op=OTX_CMD_STATUS;
        else if(!strcmp(cmd,"profiles")) r.op=OTX_CMD_PROFILES;
        else if(!strcmp(cmd,"stop")) r.op=OTX_CMD_STOP;
        else if(!strcmp(cmd,"pause")) r.op=OTX_CMD_PAUSE;
        else if(!strcmp(cmd,"resume")) r.op=OTX_CMD_RESUME;
        else if(!strcmp(cmd,"reload")) r.op=OTX_CMD_RELOAD;
    } else if(!strcmp(cmd,"start") && argc==2 && integer(argv[1],1,Q2PX_OTX_BOT_MAX,&r.numbers[0])) r.op=OTX_CMD_START;
    else if(!strcmp(cmd,"bot") && argc==5 && integer(argv[1],1,Q2PX_OTX_BOT_MAX,&r.numbers[0]) &&
        integer(argv[2],0,200,&r.numbers[1]) && name(argv[3],32,0) &&
        integer(argv[4],0,UINT32_MAX,&r.numbers[2])) { r.op=OTX_CMD_BOT;strcpy(r.text,argv[3]); }
    else if(!strcmp(cmd,"timing") && argc==5 && integer(argv[1],0,86400,&r.numbers[0]) &&
        integer(argv[2],0,86400,&r.numbers[1]) && integer(argv[3],0,86400,&r.numbers[2]) &&
        integer(argv[4],1,86400,&r.numbers[3])) r.op=OTX_CMD_TIMING;
    else if(!strcmp(cmd,"maps") && argc>=2) {
        for(int i=1;i<argc;i++) {
            if(!name(argv[i],64,1) || strlen(r.text)+strlen(argv[i])+2>sizeof(r.text))
                return fail(reason,size,"Invalid or overlong map list.");
            if(i>1) strcat(r.text," ");
            strcat(r.text,argv[i]);
        }
        if(maps(r.text)) r.op=OTX_CMD_MAPS;
    } else if(argc==2 && (!strcmp(cmd,"save")||!strcmp(cmd,"load")) && name(argv[1],32,0)) {
        r.op=!strcmp(cmd,"save") ? OTX_CMD_SAVE : OTX_CMD_LOAD;strcpy(r.text,argv[1]);
    } else if(argc==2 && !strcmp(cmd,"import") && (strlen(argv[1])==Q2PX_OTX_CONFIG_BYTES*2 || strlen(argv[1])==Q2PX_OTX_CONFIG_V2_BYTES*2 || strlen(argv[1])==Q2PX_OTX_CONFIG_V1_BYTES*2)) {
        unsigned char bytes[Q2PX_OTX_CONFIG_BYTES];size_t length=strlen(argv[1])/2;
        for(unsigned i=0;i<length;i++) {
            int a=digit(argv[1][i*2]),b=digit(argv[1][i*2+1]);
            if(a<0 || b<0)return fail(reason,size,"Invalid encoded configuration.");
            bytes[i]=(unsigned char)(a*16+b);
        }
        if(Q2PX_OTX_DecodeConfig(bytes,length,&r.config))r.op=OTX_CMD_IMPORT;
    }
    if(!r.op) return fail(reason,size,"Invalid command or arguments. Use otx help.");
    *out=r;if(reason && size)*reason=0;return 1;
}
int Q2PX_OTX_ValidateConfig(const q2px_otx_config_t *c,char *reason,size_t size)
{
    if(!c || c->schema!=Q2PX_OTX_SCHEMA) return fail(reason,size,"Unsupported configuration schema.");
    if(c->session>Q2PX_OTX_BOT_MAX || c->paused>1 || c->warmup_seconds>86400 || c->grace_seconds>86400 ||
       c->idle_seconds>86400 || !c->match_seconds || c->match_seconds>86400)
        return fail(reason,size,"Session or timing is out of range.");
    for(int i=0;i<Q2PX_OTX_BOT_MAX;i++)
        if(c->bots[i].skill>200 || !memchr(c->bots[i].profile,0,sizeof(c->bots[i].profile)) ||
           !name(c->bots[i].profile,sizeof(c->bots[i].profile),0)) return fail(reason,size,"Invalid bot skill or profile identifier.");
    if(!maps(c->maps)) return fail(reason,size,"Invalid, duplicate or overlong map list.");
    if(reason && size)*reason=0;
    return 1;
}
int Q2PX_OTX_EditConfig(const q2px_otx_request_t *r,q2px_otx_config_t *c)
{
    if(!r || !c) return 0;
    q2px_otx_config_t next=*c;
    switch(r->op) {
    case OTX_CMD_IMPORT:next=r->config;break;
    case OTX_CMD_START: next.session=r->numbers[0];next.paused=0;break;
    case OTX_CMD_STOP: next.session=0;next.paused=0;break;
    case OTX_CMD_PAUSE: next.paused=1;break;
    case OTX_CMD_RESUME: next.paused=0;break;
    case OTX_CMD_BOT:
        if(r->numbers[0]<1 || r->numbers[0]>Q2PX_OTX_BOT_MAX || !memchr(r->text,0,32)) return 0;
        next.bots[r->numbers[0]-1].skill=r->numbers[1];next.bots[r->numbers[0]-1].seed=r->numbers[2];
        strcpy(next.bots[r->numbers[0]-1].profile,r->text);break;
    case OTX_CMD_TIMING:
        next.warmup_seconds=r->numbers[0];next.grace_seconds=r->numbers[1];
        next.idle_seconds=r->numbers[2];next.match_seconds=r->numbers[3];break;
    case OTX_CMD_MAPS:
        if(!memchr(r->text,0,sizeof(r->text))) return 0;
        strcpy(next.maps,r->text);break;
    default:return 0;
    }
    if(!Q2PX_OTX_ValidateConfig(&next,NULL,0)) return 0;
    *c=next;return 1;
}
static void put32(unsigned char *p,uint32_t n)
{ p[0]=n;p[1]=n>>8;p[2]=n>>16;p[3]=n>>24; }
static uint32_t get32(const unsigned char *p)
{ return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24; }
static uint32_t hash(const unsigned char *p,size_t n)
{ uint32_t h=2166136261u;while(n--)h=(h^*p++)*16777619u;return h; }
int Q2PX_OTX_EncodeConfig(const q2px_otx_config_t *c,void *bytes,size_t length)
{
    unsigned char *p=bytes,*start=bytes;
    if(!p || length!=Q2PX_OTX_CONFIG_BYTES || !Q2PX_OTX_ValidateConfig(c,NULL,0)) return 0;
    memset(p,0,length);memcpy(p,"OTXCFG3\0",8);put32(p+8,3);put32(p+12,Q2PX_OTX_CONFIG_BYTES-20);p+=20;
    const uint32_t fields[]={c->schema,c->session,c->paused,c->warmup_seconds,c->grace_seconds,c->idle_seconds,c->match_seconds};
    for(unsigned i=0;i<7;i++,p+=4)put32(p,fields[i]);
    for(int i=0;i<Q2PX_OTX_BOT_MAX;i++) {
        put32(p,c->bots[i].skill);put32(p+4,c->bots[i].seed);strcpy((char *)p+8,c->bots[i].profile);p+=40;
    }
    strcpy((char *)p,c->maps);put32(start+16,hash(start+20,Q2PX_OTX_CONFIG_BYTES-20));return 1;
}
int Q2PX_OTX_DecodeConfig(const void *bytes,size_t length,q2px_otx_config_t *out)
{
    const unsigned char *p=bytes;q2px_otx_config_t next={0};
    if(!p || !out || (length!=Q2PX_OTX_CONFIG_BYTES && length!=Q2PX_OTX_CONFIG_V2_BYTES && length!=Q2PX_OTX_CONFIG_V1_BYTES))return 0;
    unsigned version=length==Q2PX_OTX_CONFIG_V1_BYTES ? 1 : length==Q2PX_OTX_CONFIG_V2_BYTES ? 2 : 3;
    int count=version==1 ? 2 : version==2 ? 4 : Q2PX_OTX_BOT_MAX;
    if(memcmp(p,version==1 ? "OTXCFG1\0" : version==2 ? "OTXCFG2\0" : "OTXCFG3\0",8) || get32(p+8)!=version ||
       get32(p+12)!=length-20 || get32(p+16)!=hash(p+20,length-20))return 0;
    p+=20;next.schema=get32(p);next.session=get32(p+4);next.paused=get32(p+8);
    next.warmup_seconds=get32(p+12);next.grace_seconds=get32(p+16);
    next.idle_seconds=get32(p+20);next.match_seconds=get32(p+24);p+=28;
    for(int i=0;i<count;i++) {
        next.bots[i].skill=get32(p);next.bots[i].seed=get32(p+4);memcpy(next.bots[i].profile,p+8,32);p+=40;
    }
    memcpy(next.maps,p,256);
    if(next.schema!=version || next.session>(unsigned)count)return 0;
    if(version<Q2PX_OTX_SCHEMA) {
        next.schema=Q2PX_OTX_SCHEMA;
        for(int i=count;i<Q2PX_OTX_BOT_MAX;i++) {
            next.bots[i].skill=i==4 ? 50 : 100;next.bots[i].seed=i+1;
            strcpy(next.bots[i].profile,i==2 ? "david" : i==3 ? "syanid" : "noob");
        }
    }
    if(!Q2PX_OTX_ValidateConfig(&next,NULL,0)) return 0;
    *out=next;return 1;
}
int Q2PX_OTX_RequestText(const q2px_otx_request_t *r,char *text,size_t size)
{
    int n=-1;
    if(!r || !text || !size) return 0;
    switch(r->op) {
    case OTX_CMD_IMPORT: {
        unsigned char bytes[Q2PX_OTX_CONFIG_BYTES];static const char hex[]="0123456789abcdef";
        if(size<12+2*sizeof(bytes) || !Q2PX_OTX_EncodeConfig(&r->config,bytes,sizeof(bytes)))return 0;
        memcpy(text,"otx import ",11);
        for(unsigned i=0;i<sizeof(bytes);i++) { text[11+i*2]=hex[bytes[i]>>4];text[12+i*2]=hex[bytes[i]&15]; }
        text[11+2*sizeof(bytes)]=0;return 1;
    }
    case OTX_CMD_STATUS:n=snprintf(text,size,"otx status");break;
    case OTX_CMD_PROFILES:n=snprintf(text,size,"otx profiles");break;
    case OTX_CMD_START:n=snprintf(text,size,"otx start %u",r->numbers[0]);break;
    case OTX_CMD_STOP:n=snprintf(text,size,"otx stop");break;
    case OTX_CMD_PAUSE:n=snprintf(text,size,"otx pause");break;
    case OTX_CMD_RESUME:n=snprintf(text,size,"otx resume");break;
    case OTX_CMD_RELOAD:n=snprintf(text,size,"otx reload");break;
    case OTX_CMD_BOT:
        if(!memchr(r->text,0,32) || !name(r->text,32,0)) return 0;
        n=snprintf(text,size,"otx bot %u %u %s %u",r->numbers[0],r->numbers[1],r->text,r->numbers[2]);break;
    case OTX_CMD_TIMING:n=snprintf(text,size,"otx timing %u %u %u %u",r->numbers[0],r->numbers[1],r->numbers[2],r->numbers[3]);break;
    case OTX_CMD_MAPS:
        if(!maps(r->text)) return 0;
        n=snprintf(text,size,"otx maps %s",r->text);break;
    case OTX_CMD_SAVE:case OTX_CMD_LOAD:
        if(!memchr(r->text,0,32) || !name(r->text,32,0)) return 0;
        n=snprintf(text,size,"otx %s %s",r->op==OTX_CMD_SAVE ? "save" : "load",r->text);break;
    }
    return n>=0 && (size_t)n<size;
}
