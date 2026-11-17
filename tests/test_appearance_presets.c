
int palette_test_main(void);
#define main palette_test_main
#include "test_menu_colors.c"
#undef main
#include "../src/client/appearance_preset.c"
#include <errno.h>
static FILE *out_file;
static int fail_replace, short_write, readonly, writes, reads;
static char values[128][128];
static const char *arg;
int Cmd_Argc(void) {return 2;}
char *Cmd_Argv(int n) {return (char *)(n==1 ? arg : "cl_appearance_preset_factory");}
void Cmd_AddCommand(const char *name,xcommand_t f) {}
void Cvar_SetByVar(cvar_t *v,const char *value,from_t from)
{
    int i=v-vars; assert(i>=0 && i<128); Q_strlcpy(values[i],value,sizeof(values[i]));
    set(v->name,values[i]);
}
cvar_t *Cvar_Set(const char *n,const char *v) {cvar_t *c=Cvar_Get(n,v,0);Cvar_SetByVar(c,v,FROM_MENU);return c;}
int Cvar_VariableInteger(const char *n) {return !strcmp(n,"q2prox_config_readonly") ? readonly : 0;}
void Z_Free(void *p) {free(p);}
static const char *local(const char *path)
{
    const char prefix[]="q2pro-x/appearance_presets/";
    assert(!strncmp(path,prefix,sizeof(prefix)-1));
    const char *name=path+sizeof(prefix)-1;
    assert(*name && !strchr(name,'/') && !strchr(name,'\\'));
    return name;
}
int64_t FS_OpenFile(const char *path,qhandle_t *f,unsigned flags)
{
    assert(flags==(FS_MODE_WRITE|FS_PATH_BASE));writes++;
    out_file=fopen(local(path),"wb");*f=out_file?1:0;return out_file?0:-1;
}
int FS_CloseFile(qhandle_t f) {return fclose(out_file);}
int FS_FPrintf(qhandle_t f,const char *fmt,...)
{
    char buf[4096];va_list va;va_start(va,fmt);int n=vsnprintf(buf,sizeof(buf),fmt,va);va_end(va);
    if(short_write && writes%2) return -1;
    return fwrite(buf,1,n,out_file)==n ? n : -1;
}
int FS_LoadFileEx(const char *path,void **buffer,unsigned flags,memtag_t tag)
{
    assert(flags==AP_READ);reads++;
    FILE *f=fopen(local(path),"rb");if(!f)return Q_ERR(ENOENT);
    fseek(f,0,SEEK_END);int n=ftell(f);rewind(f);
    if(buffer) {*buffer=malloc(n+1);assert(fread(*buffer,1,n,f)==n);((char *)*buffer)[n]=0;}
    fclose(f);return n;
}
int FS_ReplaceFileEx(const char *a,const char *b,unsigned flags)
{
    assert(flags==FS_PATH_BASE);if(fail_replace)return -1;
    remove(local(b));return rename(local(a),local(b));
}
int FS_RenameFileEx(const char *a,const char *b,unsigned flags)
{ assert(flags==FS_PATH_BASE);FILE *f=fopen(local(b),"rb");if(f){fclose(f);return -1;}return rename(local(a),local(b)); }
int FS_RemoveFileEx(const char *path,unsigned flags) {assert(flags==FS_PATH_BASE);return remove(local(path));}
static void same(const ap_snapshot_t *a,const ap_snapshot_t *b)
{assert(!strcmp(a->name,b->name));for(int i=0;i<MenuColors_SettingCount();i++)assert(!strcmp(a->value[i],b->value[i]));}
int main(int argc, char **argv)
{
    MenuColors_Init();CL_AppearancePreset_Init();
    if(argc==2 && !strcmp(argv[1],"--reload")) {
        /* A fresh process has no cached slot names or cvar state. */
        for(int slot=1;slot<=6;slot++) {
            ap_snapshot_t saved; char name[96]; assert(ap_read(slot,&saved));
            CL_AppearancePreset_LoadSlot(slot);
            for(int i=0;i<MenuColors_SettingCount();i++)
                assert(!strcmp(MenuColors_Setting(i)->string,saved.value[i]));
            assert(CL_AppearancePreset_SlotDisplayName(slot,name,sizeof(name)) && !strcmp(name,saved.name));
        }
        puts("Appearance restart PASS: six snapshots, names and all 90 values restored in fresh process");
        return 0;
    }
    assert(MenuColors_SettingCount()==90);
    for(int i=0;i<MenuColors_SettingCount();i++) {
        assert(strncmp(MenuColors_Setting(i)->name,"cl_avfx",7));
        for(int j=0;j<i;j++)assert(MenuColors_Setting(i)!=MenuColors_Setting(j));
    }
    /* All 20 themes, original restoration and six independent slots. */
    for(int i=0;i<q_countof(ap_themes);i++) {
        arg=ap_themes[i].id;ap_factory_f();
        assert(MenuColors_Custom(MENU_COLOR_TEXT)&&MenuColors_Custom(MENU_COLOR_CON_TEXT));
        assert(MenuColors_Custom(MENU_COLOR_DIALOG_PANEL));
        assert(!strcmp(colors[MENU_COLOR_DIALOG_PANEL]->string,ap_themes[i].panel));
        assert(MenuColors_Custom(MENU_COLOR_WINDOW_PANEL));
        assert(!strcmp(colors[MENU_COLOR_WINDOW_PANEL]->string,ap_themes[i].panel));
        assert(!strcmp(colors[MENU_COLOR_WINDOW_BUTTON_TEXT]->string,ap_themes[i].text));
        assert(!strcmp(colors[MENU_COLOR_DIALOG_TEXT]->string,ap_themes[i].text));
        assert(!strcmp(colors[MENU_COLOR_SELECTION]->string,ap_themes[i].selection));
    }
    arg="default";ap_factory_f();
    for(int i=0;i<MenuColors_SettingCount();i++)assert(!strcmp(MenuColors_Setting(i)->string,MenuColors_Setting(i)->default_string));
    assert(CL_AppearancePreset_CommitSlotName(1,"\xcc\xee\xb8 \xec\xe5\xed\xfe")); /* Russian CP1251 follows the shared field contract. */
    arg="fire";ap_factory_f();assert(CL_AppearancePreset_SaveSlot(1,false));
    ap_snapshot_t original,after;assert(ap_read(1,&original));
    for(int i=2;i<=6;i++) assert(CL_AppearancePreset_SaveSlot(i,false));
    assert(!CL_AppearancePreset_SaveSlot(0,true)&&!CL_AppearancePreset_SaveSlot(7,true));
    assert(!CL_AppearancePreset_SaveSlot(1,false));
    arg="ice";ap_factory_f();fail_replace=1;assert(!CL_AppearancePreset_SaveSlot(1,true));
    assert(ap_read(1,&after));same(&original,&after);fail_replace=0;
    short_write=1;
    if(writes%2)writes++; /* the next write is odd */
    assert(!CL_AppearancePreset_SaveSlot(1,true));short_write=0;
    assert(ap_read(1,&after));same(&original,&after);
    readonly=1;int before=writes;assert(!CL_AppearancePreset_SaveSlot(1,true)&&writes==before);readonly=0;
    CL_AppearancePreset_LoadSlot(1);assert(!strcmp(colors[MENU_COLOR_SELECTION]->string,ap_themes[0].selection));
    assert(CL_AppearancePreset_CommitSlotName(1,"Renamed"));assert(ap_read(1,&after));
    assert(!strcmp(after.name,"Renamed"));for(int i=0;i<MenuColors_SettingCount();i++)assert(!strcmp(original.value[i],after.value[i]));
    assert(!CL_AppearancePreset_CommitSlotName(2,"Renamed"));
    assert(!CL_AppearancePreset_CommitSlotName(1,"bad\";quit"));
    /* Parser rejects truncation, duplicate keys, injected commands before any apply. */
    assert(!ap_parse("Q2PROX_APPEARANCE 1 \"bad\"\nquit\n",&after));
    void *raw;assert(FS_LoadFileEx("q2pro-x/appearance_presets/user_1.dat",&raw,AP_READ,TAG_FILESYSTEM)>0);
    char *p=malloc(strlen(raw)+100);sprintf(p,"%s\nquit\n",(char *)raw);assert(!ap_parse(p,&after));free(p);free(raw);
    /* An actual v1 file upgrades its 56 settings without writes or ambient-state leakage. */
    char legacy[16000]="Q2PROX_APPEARANCE 1 \"Legacy\"\n";
    for(int i=0;i<MenuColors_SettingCount();i++)if(!ap_dialog_setting(MenuColors_Setting(i)->name) && !ap_window_setting(MenuColors_Setting(i)->name)) {
        char line[256];snprintf(line,sizeof(line),"%s \"%s\"\n",MenuColors_Setting(i)->name,original.value[i]);strcat(legacy,line);
    }
    int old_writes=writes;assert(ap_parse(legacy,&after));assert(writes==old_writes);
    assert(!strcmp(ap_snapshot_value(&after,"cl_menu_dialog_color_panel"),ap_snapshot_value(&original,"cl_menu_color_panel")));
    assert(!strcmp(ap_snapshot_value(&after,"cl_menu_dialog_default"),"0"));
    char bad[16000];strcpy(bad,legacy);strstr(bad,"APPEARANCE 1")[11]='2';assert(!ap_parse(bad,&after));
    char v2[16000]="Q2PROX_APPEARANCE 2 \"Previous\"\n";
    for(int i=0;i<MenuColors_SettingCount();i++)if(!ap_window_setting(MenuColors_Setting(i)->name)) {
        char line[256];snprintf(line,sizeof(line),"%s \"%s\"\n",MenuColors_Setting(i)->name,original.value[i]);strcat(v2,line);
    }
    assert(ap_parse(v2,&after));assert(writes==old_writes);
    assert(!strcmp(ap_snapshot_value(&after,"cl_window_color_panel"),ap_snapshot_value(&original,"cl_menu_color_panel")));
    assert(!strcmp(ap_snapshot_value(&after,"cl_window_colors_default"),"0"));
    strcat(legacy,"cl_menu_color_text \"#ffffff\"\n");assert(!ap_parse(legacy,&after));
    before=reads;for(int i=0;i<100;i++){char name[96];CL_AppearancePreset_SlotDisplayName(1,name,sizeof(name));}assert(reads==before);
    assert(CL_AppearancePreset_CommitSlotName(6,"\xcc\xee\xb8 \xec\xe5\xed\xfe"));
    puts("Appearance presets PASS: 20 themes, six slots, exact roundtrip, Russian name, rename/duplicate, replace/short-write/read-only failure, rejection, no draw-time reads");
    return 0;
}
