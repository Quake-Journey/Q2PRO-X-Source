/* UI appearance only. Strict non-executable snapshots, atomic base-path writes. */
#include "client.h"
#include "menu_colors.h"
#include "appearance_preset.h"
#define AP_MAX 128
#define AP_READ (FS_TYPE_REAL | FS_PATH_BASE)
typedef struct { char name[96]; char value[AP_MAX][64]; } ap_snapshot_t;
static cvar_t *ap_names[Q2PX_APPEARANCE_SLOTS];
static bool ap_names_loaded[Q2PX_APPEARANCE_SLOTS];
static bool ap_slot(int slot) { return slot>=1 && slot<=Q2PX_APPEARANCE_SLOTS; }
static void ap_path(int slot, char *out, size_t n)
{ Q_snprintf(out,n,"q2pro-x/appearance_presets/user_%d.dat",slot); }
const char *CL_AppearancePreset_SlotNameCvar(int slot)
{ return ap_slot(slot) ? va("cl_appearance_user_name_%d",slot) : ""; }
static bool ap_name(const char *s, char *out, size_t n)
{
    while (*s && (byte)*s<=32) s++;
    size_t len=strlen(s);
    while (len && (byte)s[len-1]<=32) len--;
    if (!len || len>=n) return false;
    for (size_t i=0;i<len;i++)
        if ((byte)s[i]<32 || s[i]=='"' || s[i]=='\\' || s[i]==';' || s[i]==127) return false;
    memcpy(out,s,len); out[len]=0; return true;
}
static bool ap_value(cvar_t *v,const char *s)
{
    if (!v || strlen(s)>=64) return false;
    if (strstr(v->name,"color") && !strstr(v->name,"default")) {
        color_t c; return SCR_ParseColor(s,&c);
    }
    char *end; double f=strtod(s,&end);
    return end!=s && !*end && isfinite(f) && isfinite((float)f);
}
/* v1 snapshots contain the original 56 settings. v2 adds dialog styling.
 * Upgrade in memory; never rewrite a user's snapshot just by reading it. */
static bool ap_dialog_setting(const char *name)
{ return !strncmp(name,"cl_menu_dialog_",15); }
static const char *ap_snapshot_value(const ap_snapshot_t *s,const char *name)
{
    for(int i=0;i<MenuColors_SettingCount();i++)
        if(!strcmp(MenuColors_Setting(i)->name,name))return s->value[i];
    return "";
}
static void ap_upgrade_dialog(ap_snapshot_t *out)
{
    const char *sources[]={"cl_menu_color_panel","cl_menu_color_title","cl_menu_color_text",
        "cl_menu_color_accent","cl_menu_color_section","cl_menu_color_selection",
        "cl_menu_color_text","cl_menu_color_selected_text","cl_menu_color_background",
        "cl_menu_color_text","cl_menu_color_accent"};
    for(int i=0;i<MenuColors_SettingCount();i++) {
        const char *name=MenuColors_Setting(i)->name,*value=NULL;
        if(i>=MENU_COLOR_DIALOG_PANEL && i<=MENU_COLOR_DIALOG_ERROR)
            value=ap_snapshot_value(out,sources[i-MENU_COLOR_DIALOG_PANEL]);
        else if(!strcmp(name,"cl_menu_dialog_default"))value=ap_snapshot_value(out,"cl_menu_colors_default");
        else if(!strcmp(ap_snapshot_value(out,"cl_menu_sizes_default"),"0")) {
            if(!strcmp(name,"cl_menu_dialog_size_title"))value=ap_snapshot_value(out,"cl_menu_size_title");
            if(!strcmp(name,"cl_menu_dialog_size_text")||!strcmp(name,"cl_menu_dialog_size_button"))value=ap_snapshot_value(out,"cl_menu_size_item");
        }
        if(value)Q_strlcpy(out->value[i],value,sizeof(out->value[i]));
    }
}
/* v3 adds shared browser/overlay chrome. v1/v2 files remain readable without
 * disk writes; their new palette is derived from the saved menu theme. */
static bool ap_window_setting(const char *name)
{ return !strncmp(name,"cl_window_color",15); }
static void ap_upgrade_windows(ap_snapshot_t *out)
{
    const char *sources[] = {"cl_menu_color_panel","cl_menu_color_section","cl_menu_color_title","cl_menu_color_text","cl_menu_color_hint","cl_menu_color_accent","cl_menu_color_accent","cl_menu_color_section","cl_menu_color_selection","cl_menu_color_text","cl_menu_color_selection","cl_menu_color_selected_text","cl_menu_color_background","cl_menu_color_text","cl_menu_color_accent",NULL,NULL,NULL};
    for (int i=0;i<MenuColors_SettingCount();i++) {
        const char *value=NULL;
        if(i>=MENU_COLOR_WINDOW_PANEL && i<MENU_COLOR_COUNT) {
            const char *source=sources[i-MENU_COLOR_WINDOW_PANEL];
            if(source)value=ap_snapshot_value(out,source);
        } else if(!strcmp(MenuColors_Setting(i)->name,"cl_window_colors_default"))
            value=ap_snapshot_value(out,"cl_menu_colors_default");
        if(value)Q_strlcpy(out->value[i],value,sizeof(out->value[i]));
    }
}
static bool ap_parse(const char *raw, ap_snapshot_t *out)
{
    const char *p=raw; bool seen[AP_MAX]={false}; int count=MenuColors_SettingCount();
    if(count>AP_MAX || strcmp(COM_Parse(&p),"Q2PROX_APPEARANCE"))return false;
    const char *version=COM_Parse(&p);
    bool legacy=!strcmp(version,"1");
    bool old_windows=legacy || !strcmp(version,"2");
    if(!old_windows && strcmp(version,"3"))return false;
    if(!ap_name(COM_Parse(&p),out->name,sizeof(out->name)))return false;
    for(int i=0;i<count;i++)Q_strlcpy(out->value[i],MenuColors_Setting(i)->default_string,sizeof(out->value[i]));
    for(;;) {
        const char *key=COM_Parse(&p);int i;
        if(!*key)break;
        for(i=0;i<count;i++)if(!strcmp(key,MenuColors_Setting(i)->name))break;
        if(i==count || seen[i] || (legacy && ap_dialog_setting(key)) || (old_windows && ap_window_setting(key)))return false;
        const char *value=COM_Parse(&p);
        if(!ap_value(MenuColors_Setting(i),value))return false;
        Q_strlcpy(out->value[i],value,sizeof(out->value[i]));seen[i]=true;
    }
    for(int i=0;i<count;i++)
        if(!seen[i] && !(legacy && ap_dialog_setting(MenuColors_Setting(i)->name)) && !(old_windows && ap_window_setting(MenuColors_Setting(i)->name)))return false;
    if(legacy)ap_upgrade_dialog(out);
    if(old_windows)ap_upgrade_windows(out);
    return true;
}
static bool ap_read(int slot, ap_snapshot_t *out)
{
    if(!ap_slot(slot)) return false;
    char path[MAX_QPATH]; ap_path(slot,path,sizeof(path)); void *raw=NULL;
    int len=FS_LoadFileEx(path,&raw,AP_READ,TAG_FILESYSTEM);
    bool ok=len>0 && len<32768 && raw && strlen(raw)==len && ap_parse(raw,out);
    if(raw) FS_FreeFile(raw);
    return ok;
}
static bool ap_write(int slot,const ap_snapshot_t *s,bool overwrite)
{
    if(!ap_slot(slot) || Cvar_VariableInteger("q2prox_config_readonly")) return false;
    char path[MAX_QPATH], temp[MAX_QPATH+8];ap_path(slot,path,sizeof(path));Q_snprintf(temp,sizeof(temp),"%s.tmp",path);
    qhandle_t f=0;
    if(FS_OpenFile(temp,&f,FS_MODE_WRITE|FS_PATH_BASE)<0 || !f) return false;
    FS_FPrintf(f,"Q2PROX_APPEARANCE 3 \"%s\"\n",s->name);
    for(int i=0;i<MenuColors_SettingCount();i++) FS_FPrintf(f,"%s \"%s\"\n",MenuColors_Setting(i)->name,s->value[i]);
    FS_CloseFile(f);
    void *raw=NULL;int len=FS_LoadFileEx(temp,&raw,AP_READ,TAG_FILESYSTEM);ap_snapshot_t checked;
    bool ok=len>0 && raw && strlen(raw)==len && ap_parse(raw,&checked) && !strcmp(s->name,checked.name);
    for(int i=0;ok && i<MenuColors_SettingCount();i++) ok=!strcmp(s->value[i],checked.value[i]);
    if(raw) FS_FreeFile(raw);
    if(ok) ok=!(overwrite ? FS_ReplaceFileEx(temp,path,FS_PATH_BASE) : FS_RenameFileEx(temp,path,FS_PATH_BASE));
    if(!ok) FS_RemoveFileEx(temp,FS_PATH_BASE);
    return ok;
}
bool CL_AppearancePreset_SlotExists(int slot)
{ char p[MAX_QPATH];if(!ap_slot(slot))return false;ap_path(slot,p,sizeof(p));return FS_FileExistsEx(p,AP_READ); }
bool CL_AppearancePreset_SlotLoadable(int slot)
{ ap_snapshot_t s;return ap_read(slot,&s); }
bool CL_AppearancePreset_SlotDisplayName(int slot,char *out,size_t size)
{
    if(!ap_slot(slot))return false;
    ap_snapshot_t s;
    if(!ap_names_loaded[slot-1]) {
        ap_names_loaded[slot-1]=true;
        if(ap_read(slot,&s))Cvar_SetByVar(ap_names[slot-1],s.name,FROM_CODE);
    }
    if(ap_names[slot-1]->string[0]) Q_strlcpy(out,ap_names[slot-1]->string,size);
    else Q_snprintf(out,size,"Preset %d",slot);
    return true;
}
int CL_AppearancePreset_FindNameDuplicate(int slot,const char *name)
{
    char clean[96],other[96];if(!ap_name(name,clean,sizeof(clean)))return 0;
    for(int i=1;i<=Q2PX_APPEARANCE_SLOTS;i++)
        if(i!=slot && CL_AppearancePreset_SlotExists(i) && CL_AppearancePreset_SlotDisplayName(i,other,sizeof(other)) && !Q_stricmp(other,clean))return i;
    return 0;
}
bool CL_AppearancePreset_CommitSlotName(int slot,const char *name)
{
    ap_snapshot_t s;char clean[96];
    if(!ap_slot(slot)||!ap_name(name,clean,sizeof(clean))||CL_AppearancePreset_FindNameDuplicate(slot,clean))return false;
    if(CL_AppearancePreset_SlotExists(slot)) {
        if(!ap_read(slot,&s))return false;
        Q_strlcpy(s.name,clean,sizeof(s.name));if(!ap_write(slot,&s,true))return false;
    }
    Cvar_SetByVar(ap_names[slot-1],clean,FROM_CODE);return true;
}
bool CL_AppearancePreset_SaveSlot(int slot,bool overwrite)
{
    if(!ap_slot(slot)||(!overwrite && CL_AppearancePreset_SlotExists(slot)))return false;
    ap_snapshot_t s;
    CL_AppearancePreset_SlotDisplayName(slot,s.name,sizeof(s.name));
    if(CL_AppearancePreset_FindNameDuplicate(slot,s.name))return false;
    for(int i=0;i<MenuColors_SettingCount();i++) {
        cvar_t *v=MenuColors_Setting(i);
        if(!ap_value(v,v->string))return false;
        Q_strlcpy(s.value[i],v->string,sizeof(s.value[i]));
    }
    return ap_write(slot,&s,overwrite);
}
void CL_AppearancePreset_LoadSlot(int slot)
{
    ap_snapshot_t s;if(!ap_read(slot,&s)){Com_EPrintf("Appearance preset: unreadable slot %d\n",slot);return;}
    for(int i=0;i<MenuColors_SettingCount();i++) Cvar_SetByVar(MenuColors_Setting(i),s.value[i],FROM_MENU);
}
/* Authored colours: bright readable lettering on subdued matching surfaces.
 * Accents deliberately differ from the normal and selected text. */
typedef struct {const char *id,*accent,*text,*panel,*section,*selection,*glow;} ap_theme_t;
static const ap_theme_t ap_themes[]={
    {"fire","#ff4500","#fff0df","#180b08","#532112","#91351a","#ff9900"},
    {"ice","#66ddff","#e8faff","#08141c","#193a51","#2d637d","#aaddff"},
    {"ocean","#3399ff","#eef6ff","#080d21","#172c54","#294b8b","#00ccff"},
    {"forest","#66dd88","#ecffed","#0b180f","#214a2d","#356d43","#aaff66"},
    {"amber","#ffbb44","#fff3da","#1b1309","#54401c","#846022","#ffdd77"},
    {"violet","#bb88ff","#f6edff","#160d26","#392454","#65428d","#dd99ff"},
    {"ruby","#ff5577","#fff0f4","#200911","#581b2e","#8b3046","#ff8899"},
    {"mint","#66ffcc","#eefff9","#081b17","#174c40","#26735d","#aaffee"},
    {"copper","#dd9966","#fff0e1","#1b120d","#513522","#785437","#ffbb88"},
    {"graphite","#c0c8d8","#f2f3f8","#101216","#32363e","#525a68","#dce8ff"},
    {"sand","#ddc29a","#fff7e9","#1b180f","#49402c","#756348","#ffe0a6"},
    {"rose","#ff99cc","#fff0fa","#210f1c","#532940","#804666","#ffbbdd"},
    {"lime","#bbff44","#f5ffe4","#131a08","#374818","#5a6f28","#ddff88"},
    {"turquoise","#22ddcc","#e6fffc","#071b1b","#134b48","#216e68","#88ffee"},
    {"indigo","#9999ff","#eeeefe","#101028","#2c2c58","#4b4b8e","#bbbbff"},
    {"sunset","#ff9966","#fff0ed","#20101c","#512c41","#864653","#ff77aa"},
    {"snow","#ffffff","#ffffff","#101820","#344353","#53677b","#aaddff"},
    {"coffee","#ddbb99","#fff3e8","#1c1510","#463528","#6c503b","#eebc80"},
    {"neon","#ff66ff","#f3faff","#10091d","#382043","#663870","#22ffff"},
    {"contrast","#ffff00","#ffffff","#000000","#202020","#414141","#ffffff"}
};
static void ap_factory_f(void)
{
    if(Cmd_Argc()!=2)return;
    const char *id=Cmd_Argv(1);const ap_theme_t *theme=NULL;
    for(int i=0;i<q_countof(ap_themes);i++)if(!strcmp(id,ap_themes[i].id)){theme=&ap_themes[i];break;}
    if(!theme && strcmp(id,"default")){Com_EPrintf("Unknown appearance preset\n");return;}
    for(int i=0;i<MenuColors_SettingCount();i++){cvar_t *v=MenuColors_Setting(i);Cvar_SetByVar(v,v->default_string,FROM_MENU);}
    if(!theme)return;
    for(int i=0;i<MenuColors_SettingCount();i++) {
        cvar_t *v=MenuColors_Setting(i);const char *value=NULL;
        if(strstr(v->name,"colors_default") || !strcmp(v->name,"cl_menu_version_default") || !strcmp(v->name,"cl_menu_dialog_default"))value="0";
        if(i<MENU_COLOR_COUNT) {
            value=theme->accent;
            if(i==MENU_COLOR_TEXT||i==MENU_COLOR_SELECTED_TEXT||i==MENU_COLOR_CON_TEXT||i==MENU_COLOR_CON_SELECTED_TEXT)value=theme->text;
            if(i==MENU_COLOR_BACKGROUND||i==MENU_COLOR_PANEL||i==MENU_COLOR_BUTTON_BACKGROUND)value=theme->panel;
            if(i==MENU_COLOR_SECTION||i==MENU_COLOR_CON_TOOLBAR||(i>=MENU_COLOR_CON_ALL && i<MENU_COLOR_DIALOG_PANEL))value=theme->section;
            if(i==MENU_COLOR_SELECTION||i==MENU_COLOR_CON_SELECTED)value=theme->selection;
            if(i==MENU_COLOR_LOGO_BLOOM||i==MENU_COLOR_LOGO_LIGHTNING||i==MENU_COLOR_VERSION_GLOW)value=theme->glow;
            if(i==MENU_COLOR_BUTTON_OFF)value="#808080";
            if(i==MENU_COLOR_DIALOG_PANEL||i==MENU_COLOR_DIALOG_FIELD)value=theme->panel;
            if(i==MENU_COLOR_DIALOG_BUTTON)value=theme->section;
            if(i==MENU_COLOR_DIALOG_SELECTED)value=theme->selection;
            if(i==MENU_COLOR_DIALOG_TITLE||i==MENU_COLOR_DIALOG_TEXT||i==MENU_COLOR_DIALOG_BUTTON_TEXT||i==MENU_COLOR_DIALOG_SELECTED_TEXT||i==MENU_COLOR_DIALOG_FIELD_TEXT)value=theme->text;
            if(i==MENU_COLOR_DIALOG_ERROR)value=theme->glow;
            if(i==MENU_COLOR_WINDOW_PANEL)value=theme->panel;
            if(i==MENU_COLOR_WINDOW_HEADER)value=theme->section;
            if(i==MENU_COLOR_WINDOW_TITLE)value=theme->accent;
            if(i==MENU_COLOR_WINDOW_TEXT)value=theme->text;
            if(i==MENU_COLOR_WINDOW_MUTED)value=theme->accent;
            if(i==MENU_COLOR_WINDOW_ACCENT)value=theme->accent;
            if(i==MENU_COLOR_WINDOW_BORDER)value=theme->accent;
            if(i==MENU_COLOR_WINDOW_BUTTON)value=theme->section;
            if(i==MENU_COLOR_WINDOW_HOVER)value=theme->selection;
            if(i==MENU_COLOR_WINDOW_BUTTON_TEXT)value=theme->text;
            if(i==MENU_COLOR_WINDOW_SELECTION)value=theme->selection;
            if(i==MENU_COLOR_WINDOW_SELECTED_TEXT)value=theme->text;
            if(i==MENU_COLOR_WINDOW_FIELD)value=theme->panel;
            if(i==MENU_COLOR_WINDOW_FIELD_TEXT)value=theme->text;
            if(i==MENU_COLOR_WINDOW_SCROLLBAR)value=theme->accent;
            if(i==MENU_COLOR_WINDOW_SUCCESS)value=v->default_string;
            if(i==MENU_COLOR_WINDOW_WARNING)value=v->default_string;
            if(i==MENU_COLOR_WINDOW_ERROR)value=v->default_string;

        }
        if(value)Cvar_SetByVar(v,value,FROM_MENU);
    }
    Cvar_Set("cl_menu_text_shadow","1");
}
void CL_AppearancePreset_Init(void)
{
    for(int i=0;i<Q2PX_APPEARANCE_SLOTS;i++)ap_names[i]=Cvar_Get(CL_AppearancePreset_SlotNameCvar(i+1),"",0);
    Cmd_AddCommand("cl_appearance_preset_factory",ap_factory_f);
}
