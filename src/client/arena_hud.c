#include "arena_hud.h"
#include "client/arena_loadout.h"
#include "opentdm_team_hud.h"
#include "menu_colors.h"
#include "custom_font.h"
#include "interface_font.h"
#include "client/ui.h"
#include "client/esports.h"
#include <math.h>

#define SETTINGS (CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL)
#define ROUTE_CAP 10
#define GRAPH_CAP 384
enum { AC_TEXT, AC_PANEL, AC_ACCENT, AC_HEALTH, AC_LOSS, AC_RESERVE, AC_COUNT };
static cvar_t *theme_colors, *custom[AC_COUNT];
static uint32_t colors[AC_COUNT];

static void update_palette(const cvar_t *inherit, cvar_t *const *palette)
{
    static const menu_color_role_t roles[AC_COUNT] = {
        MENU_COLOR_TEXT, MENU_COLOR_PANEL, MENU_COLOR_ACCENT,
        MENU_COLOR_WINDOW_SUCCESS, MENU_COLOR_WINDOW_ERROR, MENU_COLOR_WINDOW_WARNING
    };
    static const uint32_t defaults[AC_COUNT] = {
        MakeColor(255,255,255,255), MakeColor(9,17,26,183), MakeColor(105,219,238,238),
        MakeColor(124,235,142,255), MakeColor(255,139,92,255), MakeColor(255,215,112,250)
    };
    for (int i=0;i<AC_COUNT;i++) {
        color_t c;
        colors[i]=defaults[i];
        if (inherit->integer)
            colors[i]=MenuColors_Get(roles[i],defaults[i]);
        else if (SCR_ParseColor(palette[i]->string,&c))
            colors[i]=(c.u32&0xffffffu) | (defaults[i]&0xff000000u);
    }
}

#define LINE_COLOR colors[AC_ACCENT]
#define PLUS_COLOR colors[AC_HEALTH]
#define LOSS_COLOR colors[AC_LOSS]
static cvar_t *motion, *vitals, *profile, *safe, *route, *trail, *duration;
static cvar_t *layout[3][AH_COUNT], *records[12];
static const char *const labels[AH_COUNT] = {
    "XY / UPS","HP + ARMOR","ROUTE","RENDER / INPUT","FRAGS","LAGHAX","ITEMS","HEALTH / ARMOR","LOADOUT"
};
typedef struct { int ms; float speed; int event; } motion_point_t;
static struct {
    motion_point_t data[GRAPH_CAP];
    unsigned next, count;
    int last_ms, player, hp, armor;
    float speed, launch, landing;
    bool ground, live, jumped, landed;
    int lost[2], changed[2];
} meter;
static struct {
    vec3_t mark[ROUTE_CAP], last;
    int count, target, tick, elapsed, delta;
    int split[ROUTE_CAP], best[ROUTE_CAP];
    double start_ms;
    float exit_speed;
    bool sealed, valid, running, finished, record, had_best;
    unsigned fingerprint;
    int slot;
} run;
static struct {
    bool active;
    int drag, x, y, dx, dy, w, h;
    vrect_t rect[AH_COUNT];
} ed;

/* Measure live panels in their native HUD scales. Keep placeholders for
 * panels which have not appeared yet (e.g. the feed before the first frag). */
static struct { int w,h; vrect_t rect; } measured[AH_COUNT];
static int measured_kit_gap;

static bool local_training(void)
{
    return route->integer && cls.state == ca_active && !cls.demo.playback &&
        sv_running->integer && cls.serverAddress.type == NA_LOOPBACK &&
        cl.frame.valid && cl.frame.ps.pmove.pm_type == PM_NORMAL &&
        cl.frame.ps.stats[STAT_HEALTH] > 0;
}

static unsigned key_bytes(unsigned h, const void *buf, size_t len)
{
    const byte *p = buf;
    while (len--) h = (h ^ *p++) * 16777619u;
    return h;
}

static unsigned course_id(void)
{
    unsigned h = key_bytes(2166136261u, cl.mapname, strlen(cl.mapname));
    h = key_bytes(h, cl.gamedir, strlen(cl.gamedir));
    h = key_bytes(h, run.mark, run.count*sizeof(vec3_t));
    /* Individual fields avoid struct padding in persisted hashes. */
    const float rules[] = {cl.pmp.qwmode, cl.pmp.airaccelerate, cl.pmp.strafehack,
        cl.pmp.flyhack,cl.pmp.waterhack,cl.pmp.speedmult,cl.pmp.watermult,
        cl.pmp.maxspeed,cl.pmp.friction,cl.pmp.waterfriction,cl.pmp.flyfriction,
        cl.frame.ps.pmove.gravity, CL_FRAMETIME};
    return key_bytes(h,rules,sizeof(rules));
}

static void load_best(void)
{
    run.fingerprint = course_id();
    memset(run.best,0,sizeof(run.best));
    run.slot = run.fingerprint % q_countof(records);
    for (int k = 0; k < (int)q_countof(records); k++) {
        const char *s = records[k]->string;
        if (!*s) { run.slot=k; continue; }
        char *end;
        unsigned hash=(unsigned)strtoul(s,&end,16);
        if (hash!=run.fingerprint || end==s) continue;
        int split[ROUTE_CAP]={0};
        for (int j=1; j<run.count; j++) {
            if (*end!=':') return;
            s=end+1;
            long v=strtol(s,&end,10);
            if (s==end || v<=split[j-1] || v>3600000) return;
            split[j]=(int)v;
        }
        if (*end) return;
        memcpy(run.best,split,sizeof(split));
        run.slot=k;
        break;
    }
}

static void save_best(void)
{
    char s[160];
    int len=Q_snprintf(s,sizeof(s),"%08x",run.fingerprint);
    for (int i=1;i<run.count;i++)
        len+=Q_snprintf(s+len,sizeof(s)-len,":%d",run.split[i]);
    Cvar_SetByVar(records[run.slot],s,FROM_CONSOLE);
    memcpy(run.best,run.split,sizeof(run.best));
}

static void point_f(void)
{
    if (!local_training()) {
        Com_Printf("Enable route practice in a local game first.\n");
        return;
    }
    const char *cmd=Cmd_Argv(0);
    if (!strcmp(cmd,"route_start")) memset(&run,0,sizeof(run));
    else if (!run.count || run.sealed) {
        Com_Printf("Set a new start first.\n");
        return;
    }
    bool last=!strcmp(cmd,"route_finish");
    if (run.count>=ROUTE_CAP-(last ? 0 : 1)) {
        Com_Printf("Eight checkpoints set. Set the finish next.\n");
        return;
    }
    vec3_t p;
    VectorScale(cl.frame.ps.pmove.origin,0.125f,p);
    if (run.count && Distance(run.mark[run.count-1],p)<56.0f) {
        Com_Printf("Leave at least 56 units between gates.\n");
        return;
    }
    VectorCopy(p,run.mark[run.count]);
    run.count++;
    if (last) {
        run.sealed=true;
        load_best();
    }
    Com_Printf("Route %s [%d] at %.1f %.1f %.1f\n",cmd,run.count,p[0],p[1],p[2]);
    if (Key_GetDest() & KEY_MENU) UI_OpenMenu(UIMENU_NONE);
}

static void clear_route_f(void) { memset(&run,0,sizeof(run)); }

/* Check the entire server movement segment, including gates crossed between
 * two low-rate snapshots. Starting inside a sphere never counts as an entry. */
static float crossing(const vec3_t a,const vec3_t b,const vec3_t centre)
{
    vec3_t d,r;
    VectorSubtract(b,a,d);
    VectorSubtract(a,centre,r);
    float aa=DotProduct(d,d),bb=DotProduct(r,d),cc=DotProduct(r,r)-24*24;
    if (aa<0.0001f || bb>=0 || cc<0 || bb*bb<aa*cc) return -1;
    float t=(-bb-sqrtf(bb*bb-aa*cc))/aa;
    return t>=0 && t<=1 ? t : -1;
}

static void time_route(int ms,float speed)
{
    if (!run.sealed || !local_training()) {
        run.valid=run.running=false;
        return;
    }
    vec3_t p;
    VectorScale(cl.frame.ps.pmove.origin,0.125f,p);
    if (run.fingerprint!=course_id()) {
        run.valid=run.finished=false;
        load_best();
    }
    if (!run.valid || ms<run.tick || ms-run.tick>300 ||
        Distance(p,run.last)>384 || (cl.frame.ps.pmove.pm_flags & PMF_TIME_TELEPORT)) {
        run.valid=true;
        run.running=false;
    } else if (ms>run.tick) {
        float from=-1;
        for (int step=0;step<run.count;step++) {
            int k=run.running ? run.target : 0;
            float t=crossing(run.last,p,run.mark[k]);
            if (t<=from) break;
            from=t;
            double time=(double)run.tick+(ms-run.tick)*t;
            if (!k) {
                run.start_ms=time;
                run.target=1;
                run.running=true;
                run.finished=run.record=false;
                run.delta=0;
                run.had_best=run.best[run.count-1]>0;
                continue;
            }
            run.elapsed=Q_rint(time-run.start_ms);
            if (run.elapsed<=run.split[k-1] || run.elapsed>3600000) {
                run.running=false;
                break;
            }
            run.split[k]=run.elapsed;
            run.delta=run.had_best ? run.elapsed-run.best[k] : 0;
            run.exit_speed=speed;
            if (++run.target==run.count) {
                run.running=false;
                run.finished=true;
                run.record=!run.had_best || run.delta<0;
                if (run.record) save_best();
                break;
            }
        }
        if (run.running) {
            run.elapsed=Q_rint(ms-run.start_ms);
            if (run.elapsed>3600000) run.running=false;
        }
    }
    VectorCopy(p,run.last);
    run.tick=ms;
}

// Client-side inventory for the compact status HUD. A Q2 playerstate carries
// the current ammo bucket only. Never open the inventory on the user's behalf
// and never derive ownership or quantities from nearby world entities.
static const char *const pool_names[] = { "Shells","Bullets","Grenades","Rockets","Cells","Slugs" };
static const char *const pool_icons[] = { "a_shells","a_bullets","a_grenades","a_rockets","a_cells","a_slugs" };
static const struct {
    const char *name, *icon, *model;
    int pool;
} weapons[] = {
    {"Blaster", "w_blaster", "blast", -1},
    {"Shotgun", "w_shotgun", "shotg", LO_SHELLS},
    {"Super Shotgun", "w_sshotgun", "shotg2", LO_SHELLS},
    {"Machinegun", "w_machinegun", "machn", LO_BULLETS},
    {"Chaingun", "w_chaingun", "chain", LO_BULLETS},
    {"Grenades", "a_grenades", "handgr", LO_GRENADES},
    {"Grenade Launcher", "w_glauncher", "launch", LO_GRENADES},
    {"Rocket Launcher", "w_rlauncher", "rocket", LO_ROCKETS},
    {"HyperBlaster", "w_hyperblaster", "hyperb", LO_CELLS},
    {"Railgun", "w_railgun", "rail", LO_SLUGS},
    {"BFG10K", "w_bfg", "bfg", LO_CELLS}
};
_Static_assert(LO_COUNT == q_countof(weapons), "weapon table");
static arena_loadout_t kit;
static cvar_t *loadout, *kit_sort, *replace_status, *kit_scale, *kit_width, *kit_theme, *kit_custom[AC_COUNT];
static cvar_t *opacity[AH_COUNT];
static cvar_t *kit_icons, *kit_text, *kit_icon_alpha, *kit_text_alpha, *kit_font;

static int weapon_id(const char *item)
{
    if (!item || !*item) return -1;
    for (int i=0; i<LO_COUNT; i++)
        if (!Q_stricmp(item,weapons[i].name) || !Q_stricmp(item,weapons[i].icon))
            return i;
    return -1;
}

static int pool_id(const char *item)
{
    if (!item || !*item) return -1;
    for (int i=0; i<LO_POOLS; i++)
        if (!Q_stricmp(item,pool_names[i]) || !Q_stricmp(item,pool_icons[i]))
            return i;
    return -1;
}

static const char *stat_icon(int stat)
{
    int image=cl.frame.ps.stats[stat];
    return image>0 && image<cl.csr.max_images ? cl.configstrings[cl.csr.images+image] : NULL;
}

static int gun_id(const char *path)
{
    if (!path || !*path) return -1;
    const char *file = COM_SkipPath(path);
    for (int i=0; i<LO_COUNT; i++) {
        char name[64];
        Q_snprintf(name,sizeof(name),"models/weapons/v_%s/tris.md2",weapons[i].model);
        if (!Q_stricmp(name,path)) return i;
        Q_snprintf(name,sizeof(name),"%s.md2",weapons[i].icon);
        if (!Q_stricmp(name,file)) return i;
    }
    return -1;
}

void AH_Inventory(void)
{
    kit.inventory = true;
}

void AH_Drop(const char *name)
{
    int i=weapon_id(name);
    if (i>=0 && i!=kit.current) kit.owned[i]=false;
    int pool=pool_id(name);
    if (pool>=0) kit.ammo[pool]=-1;
}

// Explicit display order. Never reorder the protocol/model lookup table.
static const byte kit_order[LO_COUNT]={0,LO_HAND,6,1,2,3,4,7,8,9,10};

static void kit_acquisitions(arena_loadout_t *k, int pickup)
{
    // A snapshot has no acquisition times. Add newly discovered slots in a
    // stable order, preserving known chronology even when the sort is off.
    k->owned[0]=true;
    for (int j=1;j<LO_COUNT;j++) {
        int i=kit_order[j];
        if (!k->owned[i]) k->acquired[i]=0;
        else if (!k->acquired[i] && i!=pickup) k->acquired[i]=++k->sequence;
    }
    if (pickup>0 && k->owned[pickup]) k->acquired[pickup]=++k->sequence;
}

static int kit_slots(int *slots)
{
    int count=0;
    for (int k=0;k<LO_COUNT;k++) {
        int i=kit_order[k];
        if (!kit.owned[i]) continue;
        int j=count++;
        if (kit_sort->integer==1) {
            while (j>0 && kit.acquired[slots[j-1]]>kit.acquired[i]) {
                slots[j]=slots[j-1];
                --j;
            }
        }
        slots[j]=i;
    }
    return count;
}

enum { TDM_TIME=22, TDM_PHASE=26, FFA_SPECMODE=3, FFA_NAMES=10 };

static const char *kit_tdm_phase(void)
{
    if (cl.max_stats <= TDM_PHASE)
        return NULL;
    int index = cl.frame.ps.stats[TDM_PHASE];
    if (index != cl.csr.general + 6 || index >= cl.csr.end || !OTH_IsOpenTDMRuntime())
        return NULL;
    return cl.configstrings[index];
}

// Base OpenTDM grants every weapon except BFG. OpenTDM-X grants only
// map pickups. Use server image configstrings, not local assets, which
// can include every gun. No automatic inventory command or server change.
static void kit_warmup_spawn(void)
{
    static const int full[LO_POOLS] = {
        [LO_SHELLS]=100, [LO_BULLETS]=200, [LO_GRENADES]=50,
        [LO_ROCKETS]=50, [LO_CELLS]=200, [LO_SLUGS]=50
    };
    bool map_only = !Q_stricmp(cl.gamedir, "opentdm-x");
    if (map_only) {
        for (int i=1; i<cl.csr.max_images && cl.csr.images+i<cl.csr.end; i++) {
            int w = weapon_id(cl.configstrings[cl.csr.images+i]);
            if (w>0 && w!=LO_BFG)
                kit.owned[w] = true;
        }
    }
    for (int i=1; i<LO_COUNT; i++) {
        if (!map_only && i!=LO_BFG)
            kit.owned[i] = true;
        int p = weapons[i].pool;
        if (kit.owned[i] && p>=0 && kit.ammo[p]<0)
            kit.ammo[p] = full[p];
    }
    if (kit.ammo[LO_GRENADES]>0)
        kit.owned[LO_HAND] = true;
}

static void kit_reset(arena_loadout_t *k, int player, int chase)
{
    memset(k,0,sizeof(*k));
    k->player=player;
    k->chase=chase;
    k->valid=true;
    k->current=k->bucket=-1;
    k->owned[0]=true;
    for (int p=0; p<LO_POOLS; p++) k->ammo[p]=-1;
}

static const char *kit_image(const cs_remap_t *csr, const configstring_t *cs, int image)
{
    return image>0 && image<csr->max_images ? cs[csr->images+image] : NULL;
}

// Standard TDM grants for pools that are not in STAT_AMMO. Never infer
// a gun from an ammo box. A direct playerstate count always wins below.
static void kit_grant(arena_loadout_t *k, const char *name, int w, int pool, int boxes)
{
    static const int amount[LO_POOLS]={10,50,5,5,50,10};
    static const int limit[][LO_POOLS]={
        {100,200,50,50,200,50}, {150,250,50,50,250,75}, {200,300,100,100,300,100}
    };
    bool pack=name && !Q_stricmp(name,"Ammo Pack");
    bool belt=name && !Q_stricmp(name,"Bandolier");
    if (pack) k->capacity=2;
    if (belt && !k->capacity) k->capacity=1;
    if (w>=0 && w!=LO_HAND) {
        pool=weapons[w].pool;
        // A gun can replace its adjacent ammo pickup in the same frame's
        // message. The gun has its own grant in addition to the box sound.
        // Hand grenades are the ammo pickup itself.
        boxes++;
    }
    for (int p=0;p<LO_POOLS;p++) {
        if (p!=pool && !pack && !(belt && (p==LO_SHELLS || p==LO_BULLETS))) continue;
        if (k->ammo[p]<0) continue; // joined mid-life without a known count
        int add=amount[p]*(p==pool ? max(1,boxes) : 1);
        k->ammo[p]=min(k->ammo[p]+add,limit[k->capacity][p]);
    }
    if (k->ammo[LO_GRENADES]>0) k->owned[LO_HAND]=true;
}

static void kit_observe(arena_loadout_t *k, const player_state_t *ps,
                        const cs_remap_t *csr, const configstring_t *cs,
                        int active, bool demo, bool tdm, int boxes)
{
    int pickup=-1;
    int picked=ps->stats[STAT_PICKUP_STRING];
    int icon=ps->stats[STAT_PICKUP_ICON];
    if ((picked || icon) && (k->picked!=picked || k->picked_icon!=icon || boxes)) {
        const char *name=picked>0 && picked<csr->end ? cs[picked] : NULL;
        const char *image=kit_image(csr,cs,icon);
        int w=weapon_id(name);
        if (w<0) w=weapon_id(image);
        if (w>=0) {
            k->owned[w]=true;
            pickup=w;
        }
        if (tdm) {
            int p=pool_id(name);
            if (p<0) p=pool_id(image);
            kit_grant(k,name,w,p,boxes);
        }
    }
    k->picked=picked;
    k->picked_icon=icon;
    if (demo) {
        // A second pickup can overwrite the first message in one frame.
        // The selected inventory icon still identifies the owned weapon.
        int selected=weapon_id(kit_image(csr,cs,ps->stats[STAT_SELECTED_ICON]));
        if (selected>=0) k->owned[selected]=true;
    }
    int pool=pool_id(kit_image(csr,cs,ps->stats[STAT_AMMO_ICON]));
    if (active>=0) k->owned[active]=true;
    if (pool>=0) {
        k->ammo[pool]=max(0,ps->stats[STAT_AMMO]);
        if (pool==LO_GRENADES) k->owned[LO_HAND]=k->ammo[pool]>0;
    }
    k->current=active;
    k->bucket=pool;
    kit_acquisitions(k,pickup);
}

#if USE_MVD_CLIENT
void AH_RecordDemoFrame(arena_loadout_t *k, const player_state_t *ps,
                        const cs_remap_t *csr, const configstring_t *cs,
                        int slot, bool tdm, int boxes)
{
    int pm=ps->pmove.pm_type;
    bool dead=pm==PM_DEAD || pm==PM_GIB || ps->stats[STAT_HEALTH]<=0;
    int model=ps->gunindex & GUNINDEX_MASK;
    int active=model>0 && model<csr->max_models ? gun_id(cs[csr->models+model]) : -1;
    if (active<0) active=weapon_id(kit_image(csr,cs,ps->stats[STAT_HELPICON]));
    bool warmup=tdm && ps->stats[TDM_PHASE]==csr->general+6 &&
                !Q_stricmp(cs[csr->general+6],"Warmup");
    if (!k->valid || (k->dead && !dead) || (k->warmup && !warmup)) {
        bool respawn=k->valid && k->dead && !dead;
        kit_reset(k,slot,0);
        // Only a standard fresh spawn has a known base for inactive ammo.
        if (tdm && !warmup && (respawn || (active==0 && ps->stats[STAT_HEALTH]==100 &&
            !ps->stats[STAT_ARMOR] && !ps->stats[STAT_PICKUP_STRING])))
            memset(k->ammo,0,sizeof(k->ammo));
    }
    k->warmup=warmup;
    k->dead=dead;
    if (!dead) kit_observe(k,ps,csr,cs,active,true,tdm,boxes);
}
#endif

static bool demo_view, demo_follow;
static int demo_slot;

static void kit_frame(void)
{
    const int player=cl.frame.clientNum;
    demo_view=demo_follow=false;
#if USE_MVD_CLIENT
    if (cls.state==ca_active && sv_running && sv_running->integer==ss_broadcast) {
        arena_loadout_t observed;
        demo_view=MVD_DemoView(&demo_slot,&demo_follow,&observed);
        if (demo_view && demo_slot<0) {
            kit.valid=false;
            return;
        }
        if (demo_view && demo_slot==player && observed.valid && cl.frame.valid) {
            kit=observed;
            return;
        }
    }
#endif
    const int chase=cl.frame.ps.stats[STAT_CHASE];
    int pm=cl.frame.ps.pmove.pm_type;
    if (cls.state!=ca_active || !cl.frame.valid ||
        (!chase && (pm==PM_SPECTATOR || cl.frame.ps.stats[STAT_SPECTATOR]))) {
        memset(&kit,0,sizeof(kit));
        return;
    }
    bool dead=pm==PM_DEAD || pm==PM_GIB || cl.frame.ps.stats[STAT_HEALTH]<=0;
    bool snapshot=kit.inventory;
    if (kit.valid && kit.frame==cl.frame.number && !snapshot &&
        player==kit.player && chase==kit.chase && dead==kit.dead) return;
    const char *phase = !chase ? kit_tdm_phase() : NULL;
    bool warmup = phase && !Q_stricmp(phase, "Warmup");
    bool match_start = kit.warmup && phase && !Q_stricmp(phase, "Match");
    if (!kit.valid || player!=kit.player || chase!=kit.chase || cl.frame.number<kit.frame ||
        (kit.dead && !dead) || match_start) {
        kit_reset(&kit,player,chase);
    }
    kit.frame=cl.frame.number;
    kit.inventory=false;
    kit.dead=dead;
    // Keep the last loadout during death. A new life starts with fresh slots.
    if (dead) return;
    if (warmup && !kit.warmup && !cl.frame.ps.stats[STAT_SPECTATOR]) {
        // A stripped spawn can have full armor and only a blaster.
        // Do not infer a starting arsenal without an active ammo pool.
        if (!snapshot && cl.frame.ps.stats[STAT_ARMOR]>0 &&
            pool_id(stat_icon(STAT_AMMO_ICON))>=0)
            kit_warmup_spawn();
        kit.warmup = true;
    }
    // A real svc_inventory corrects the observed set, including dropped items.
    if (snapshot && !chase) {
        for (int i=1; i<MAX_ITEMS && cl.csr.items+i<cl.csr.end; i++) {
            const char *item=cl.configstrings[cl.csr.items+i];
            int w=weapon_id(item), p=pool_id(item);
            if (w>=0) kit.owned[w]=cl.inventory[i]>0;
            if (p>=0) kit.ammo[p]=max(cl.inventory[i],0);
        }
    }

    int gun=cl.frame.ps.gunindex & GUNINDEX_MASK;
    int active=gun>0 && gun<cl.csr.max_models ? gun_id(cl.configstrings[cl.csr.models+gun]) : -1;
    if (active<0) active=weapon_id(stat_icon(STAT_HELPICON));
    if (active<0 && !chase) {
        char vwep[MAX_QPATH];
        if (CL_ResolveVwepNameForSlot(player,vwep,sizeof(vwep)))
            active=gun_id(vwep);
    }
    kit_observe(&kit,&cl.frame.ps,&cl.csr,cl.configstrings,active,false,false,0);
}

typedef struct {
    const char *phase,*clock,*chase;
    qhandle_t ammo;
    bool free_camera, scores;
    char score[2*MAX_QPATH];
} arena_match_t;
static arena_match_t match_info;

static bool kit_enabled(void)
{
    return loadout && loadout->integer && cls.state==ca_active && cl.frame.valid &&
           !(cl.frame.ps.stats[STAT_LAYOUTS] & (LAYOUTS_HIDE_HUD | LAYOUTS_INTERMISSION));
}

bool AH_LoadoutActive(void)
{
    return kit_enabled() && (kit.valid || match_info.free_camera);
}

bool AH_ReplacesStatus(void)
{
    return AH_LoadoutActive() && replace_status->integer;
}

// STAT_CHASE identifies a different configstring range in each mod.
// The camera label belongs to the same status group with or without a target.

// OpenTDM right-aligns the two names by adding spaces to the configstrings.
static void kit_scores(arena_match_t *m)
{
    const int base=cl.csr.general;
    int a=cl.frame.ps.stats[18], b=cl.frame.ps.stats[19];
    if (!m->phase || !replace_status->integer || cl.max_stats<=31 ||
        !((a==base && b==base+1) || (a==base+1 && b==base))) return;
    const char *x=cl.configstrings[a], *y=cl.configstrings[b];
    while (*x==' ') x++;
    while (*y==' ') y++;
    if (!*x || !*y) return;
    int left=cl.frame.ps.stats[23], right=cl.frame.ps.stats[24];
    int personal=cl.frame.ps.stats[31];
    const char *pov=demo_view ? MVD_GetChaseTarget() : NULL;
    if (!pov && cl.frame.clientNum>=0 && cl.frame.clientNum<cl.maxclients)
        pov=cl.clientinfo[cl.frame.clientNum].name;
    Q_snprintf(m->score,sizeof(m->score),"%.16s  %d : %d  %.16s",x,left,right,y);
    bool duplicate=pov && ((!Q_stricmp(x,pov) && personal==left) ||
                           (!Q_stricmp(y,pov) && personal==right));
    if (personal && !duplicate) {
        size_t pos=strlen(m->score);
        Q_snprintf(m->score+pos,sizeof(m->score)-pos,"   %s %d",
                   SCR_ArenaRussian() ? "Фраги" : "Frags",personal);
    }
    m->scores=true;
}

static arena_match_t kit_match(void)
{
    arena_match_t m={0};
    if (!kit_enabled() || cl.max_stats<=STAT_SPECTATOR)
        return m;

    int base=cl.csr.general, first;
    int spectator=cl.frame.ps.stats[STAT_SPECTATOR];
    int chase=cl.frame.ps.stats[STAT_CHASE];
    if (demo_view && demo_slot<0) {
        m.free_camera=true;
        return m;
    }
    if (!demo_view && !Q_stricmp(cl.gamedir,"openffa")) {
        // OpenFFA uses stat_string 17 for both spectator and join prompts.
        if (spectator!=base+FFA_SPECMODE || spectator>=cl.csr.end)
            return m;
        first=base+FFA_NAMES;
    } else if (cl.max_stats>TDM_PHASE && OTH_IsOpenTDMRuntime()) {
        int phase=cl.frame.ps.stats[TDM_PHASE], clock=cl.frame.ps.stats[TDM_TIME];
        if (phase==base+6 && phase<cl.csr.end) m.phase=cl.configstrings[phase];
        if (clock==base+4 && clock<cl.csr.end) m.clock=cl.configstrings[clock];
        kit_scores(&m);
        if (!demo_view && spectator!=1) return m;
        first=base+MAX_CLIENTS;
    } else if ((spectator==1 || demo_view) && (!cl.gamedir[0] || !Q_stricmp(cl.gamedir,"baseq2"))) {
        first=cl.csr.playerskins;
    } else {
        return m;
    }

    if (demo_view) {
        m.chase=MVD_GetChaseTarget();
    } else if (!chase) {
        m.free_camera=true;
        return m;
    }
    if (!demo_view && chase>=first && chase-first<cl.maxclients && chase<cl.csr.end && cl.configstrings[chase][0]) {
        // Stock Quake II sends the skin alongside the name.
        const char *name=first==cl.csr.playerskins ? cl.clientinfo[chase-first].name : cl.configstrings[chase];
        if (name[0]) m.chase=name;
    }

    // On a POV switch the server can send an ammo count without a gun
    // model (e.g. cl_gun 0). Do not infer a weapon from a shared pool.
    int image=cl.frame.ps.stats[STAT_AMMO_ICON];
    if (m.chase && AH_ReplacesStatus() && !kit.dead && image>0 && image<cl.csr.max_images) {
        m.ammo=cl.image_precache[image];
        for (int i=0;kit.bucket>=0 && i<LO_COUNT;i++)
            if (kit.owned[i] && weapons[i].pool==kit.bucket) {
                m.ammo=0;
                break;
            }
    }
    return m;
}

bool AH_OwnsFollowLayout(void)
{
    return demo_view && demo_follow && match_info.chase && AH_ReplacesStatus();
}

bool AH_OwnsMatchStat(int stat)
{
    if (match_info.scores && (stat==18 || stat==19 || stat==23 || stat==24 || stat==31))
        return AH_ReplacesStatus();
    return (stat==STAT_CHASE && match_info.chase) ||
           (stat==STAT_SPECTATOR && (match_info.free_camera || match_info.chase)) ||
           (stat==TDM_PHASE && match_info.phase) ||
           (stat==TDM_TIME && match_info.clock);
}

bool AH_ReplacesStat(int stat)
{
    if (!AH_ReplacesStatus()) return false;
    if (stat==STAT_HEALTH || stat==STAT_HEALTH_ICON || stat==STAT_ARMOR || stat==STAT_ARMOR_ICON)
        return true;
    if (stat==STAT_HELPICON || stat==STAT_SELECTED_ICON) return weapon_id(stat_icon(stat))>=0;
    if (stat!=STAT_AMMO && stat!=STAT_AMMO_ICON) return false;
    if (match_info.ammo || kit.dead || match_info.free_camera || (kit.current==0 && !cl.frame.ps.stats[STAT_AMMO_ICON])) return true;
    if (kit.bucket<0) return false;
    for (int i=0;i<LO_COUNT;i++)
        if (kit.owned[i] && weapons[i].pool==kit.bucket) return true;
    return false;
}

void AH_Clear(void)
{
    demo_view=demo_follow=false;
    memset(&match_info,0,sizeof(match_info));
    memset(&kit,0,sizeof(kit));
    memset(&meter,0,sizeof(meter));
    memset(measured,0,sizeof(measured));
    measured_kit_gap=0;
    clear_route_f();
    AH_EditClose();
}

void AH_Frame(void)
{
    kit_frame();
    if (!motion || (!motion->integer && !vitals->integer && !route->integer)) {
        meter.live=run.running=run.valid=false;
        return;
    }
    if (cls.state!=ca_active || !cl.frame.valid) {
        meter.live=run.running=run.valid=false;
        return;
    }
    int ms=cl.servertime;
    int player=cl.frame.clientNum;
    const int v[]={cl.frame.ps.stats[STAT_HEALTH],cl.frame.ps.stats[STAT_ARMOR]};
    bool reset=!meter.live || player!=meter.player || ms<meter.last_ms || ms-meter.last_ms>500 ||
               (v[0]>0 && meter.hp<=0);
    if (!reset && ms==meter.last_ms) return;
    bool ground=(cl.frame.ps.pmove.pm_flags & PMF_ON_GROUND)!=0;
    float speed=hypotf(cl.frame.ps.pmove.velocity[0],cl.frame.ps.pmove.velocity[1])*0.125f;
    if (reset) {
        memset(&meter,0,sizeof(meter));
        meter.player=player;
        meter.ground=ground;
        meter.live=true;
    }
    int event=ground==meter.ground ? 0 : (ground ? 1 : -1);
    if (event<0) {
        meter.launch=meter.speed;
        meter.jumped=true;
        meter.landed=false;
    }
    if (event>0 && meter.jumped) {
        meter.landing=speed;
        meter.landed=true;
        meter.jumped=false;
    }
    meter.speed=speed;
    meter.ground=ground;
    meter.data[meter.next]=(motion_point_t){ms,speed,event};
    meter.next=(meter.next+1)%GRAPH_CAP;
    if (meter.count<GRAPH_CAP) meter.count++;
    int old[]={meter.hp,meter.armor};
    for (int i=0;i<2;i++) {
        if (v[i]<old[i]) {
            meter.lost[i]=old[i];
            meter.changed[i]=ms;
        } else if (v[i]>old[i]) meter.lost[i]=0;
    }
    meter.hp=v[0]; meter.armor=v[1]; meter.last_ms=ms;
    time_route(ms,speed);
}

static void print_at(int x,int y,const char *s,qhandle_t font)
{
    R_DrawString(x,y,0,MAX_STRING_CHARS,s,font);
}

static void speed_draw(int x,int y,qhandle_t font)
{
    char s[64];
    Q_snprintf(s,sizeof(s),"XY %4.0f UPS   %s",meter.speed,cls.demo.playback ? "DEMO" : "SERVER");
    print_at(x,y,s,font);
    int window=Q_rint(Q_clipf(duration->value,1,5)*1000);
    float peak=450;
    for (unsigned i=0;i<meter.count;i++)
        if (meter.last_ms-meter.data[i].ms<=window) peak=max(peak,meter.data[i].speed);
    int last=184;
    for (unsigned i=0;i<meter.count;i++) {
        const motion_point_t *p=&meter.data[(meter.next+GRAPH_CAP-1-i)%GRAPH_CAP];
        int age=meter.last_ms-p->ms;
        if (age>window) break;
        int col=183-age*183/window;
        int h=Q_rint(p->speed*23/peak);
        if (h>0) R_DrawFill32(x+col,y+34-h,max(last-col,1),h,LINE_COLOR);
        if (p->event) R_DrawFill32(x+col,y+10,1,25,p->event>0 ? PLUS_COLOR : LOSS_COLOR);
        last=col;
    }
    if (meter.landed) Q_snprintf(s,sizeof(s),"%.0f > %.0f  %+.0f",meter.launch,meter.landing,meter.landing-meter.launch);
    else if (meter.jumped) Q_snprintf(s,sizeof(s),"%.0f > ...",meter.launch);
    else Q_strlcpy(s,"TAKEOFF > LANDING",sizeof(s));
    print_at(x,y+38,s,font);
}

static void vitals_draw(int x,int y,qhandle_t font,float alpha)
{
    char t[24];
    for (int i=0;i<2;i++,y+=16) {
        int value=Q_clip(i ? meter.armor : meter.hp,0,999);
        Q_snprintf(t,sizeof(t),"%s %3d",i ? "AR" : "HP",value);
        print_at(x,y+1,t,font);
        float fade=1-(cl.time-meter.changed[i])/450.f;
        x+=54;
        for (int j=0;j<2;j++) {
            int n=Q_clip(value-j*100,0,100);
            int ghost=Q_clip(meter.lost[i]-j*100,0,100);
            int h=j ? 3 : 6, top=y+(j ? 0 : 4);
            R_DrawFill32(x,top,100,h,(colors[AC_TEXT]&0xffffffu)|((uint32_t)Q_rint(58*alpha)<<24));
            if (trail->integer && fade>0 && ghost>n)
                R_DrawFill32(x+n,top,ghost-n,h,(LOSS_COLOR&0xffffffu)|((uint32_t)Q_rint(240*alpha*min(fade,1))<<24));
            if (n) R_DrawFill32(x,top,n,h,j ? colors[AC_RESERVE] : i ? LINE_COLOR : PLUS_COLOR);
        }
        x-=54;
    }
}

static void route_draw(int x,int y,qhandle_t font)
{
    char s[64];
    if (!run.sealed) Q_snprintf(s,sizeof(s),"ROUTE %d  %s",run.count,run.count ? "GATE / FINISH" : "SET START");
    else if (run.running || run.finished)
        Q_snprintf(s,sizeof(s),"%s %d/%d  %.3fs",run.finished ? (run.record ? "PB" : "END") : "GATE",
                   run.target-1,run.count-1,run.elapsed*.001);
    else Q_snprintf(s,sizeof(s),"START  %.0f u",Distance(run.last,run.mark[0]));
    print_at(x,y,s,font);
    if (!run.sealed) return;
    if ((run.running && run.target>1) || run.finished) {
        if (run.had_best) Q_snprintf(s,sizeof(s),"%+.3fs  %.0f UPS",run.delta*.001,run.exit_speed);
        else Q_snprintf(s,sizeof(s),"%.0f UPS",run.exit_speed);
    } else if (run.best[run.count-1]>0)
        Q_snprintf(s,sizeof(s),"BEST  %.3fs",run.best[run.count-1]*.001);
    else Q_strlcpy(s,"BEST  --",sizeof(s));
    print_at(x,y+12,s,font);
}

static int active_layout(void)
{
    return profile ? Q_clip(profile->integer,0,3)-1 : -1;
}

static int left_margin(int w,int h)
{
    return safe->integer ? max(0,(w-h*16/9)/2) : 0;
}

static bool panel_position(arena_widget_t id,int w,int h,int pw,int ph,int *x,int *y,int footer)
{
    int slot=active_layout();
    if (slot<0 || w<=0 || h<=0) return false;
    if (id>=AH_LATENCY && !ed.active && pw>0 && ph>0) {
        measured[id].w=w;
        measured[id].h=h;
        measured[id].rect=(vrect_t){*x,*y,pw,ph};
    }
    int m=left_margin(w,h);
    int end=w-m;
    if (id==AH_TIMERS) end=min(end,w-LiveIT_ModColumnWidth(w,h)-4);
    int l=min(m,max(0,end-pw)), dx=max(0,end-l-pw), dy=max(0,h-footer-ph);
    int v=layout[slot][id]->integer;
    if (v<0) {
        *x=Q_clip(*x,l,l+dx);
        *y=Q_clip(*y,0,dy);
    } else {
        *x=l+Q_rint(dx*Q_clip(v%10001,0,10000)*.0001f);
        // Preserve the saved screen position until the player would actually
        // overlap this row. Rescaling every Y moved the kit into the reticle.
        int travel=(demo_view && footer) ? max(0,h-ph) : dy;
        *y=min(dy,Q_rint(travel*Q_clip(v/10001,0,10000)*.0001f));
    }
    return v>=0 || m>0;
}

bool AH_Position(arena_widget_t id,int w,int h,int pw,int ph,int *x,int *y)
{
    return panel_position(id,w,h,pw,ph,x,y,0);
}

static const vrect_t placeholders[AH_COUNT]={
    {10,54,196,56},{10,114,166,40},{10,158,196,34},
    {220,20,160,83},{220,110,184,54},{220,170,170,52},{10,170,180,36},
    {12,210,208,32},{12,246,260,29}
};

// Only rectangles actually painted in this frame are selectable. The editor
// also has placeholder rectangles for inactive panels, never expose those.
static vrect_t drawn[AH_COUNT], drawn_pickup;
static int drawn_w,drawn_h,drawn_footer;
static struct { vrect_t rect; arena_widget_t kind; } *hits;
static int hit_count, hit_capacity;

bool AH_Picking(void)
{
    return (cls.key_dest & KEY_MENU) && UI_VisualWorldMode()==1;
}

void AH_PickWindow(arena_widget_t kind,vrect_t r)
{
    if (!AH_Picking() || r.width<=0 || r.height<=0) return;
    if (r.x>=r_config.width || r.y>=r_config.height || r.x<=-r.width || r.y<=-r.height) return;
    int x=max(0,r.x), y=max(0,r.y);
    int w=min(r_config.width,(int64_t)r.x+r.width)-x, h=min(r_config.height,(int64_t)r.y+r.height)-y;
    if (w<=0 || h<=0) return;
    // A mod's right-aligned score or timer is often a vertical stack
    // of adjacent label and value commands. Leave any gaps selectable.
    if (hit_count && (kind==AH_MOD_HUD || kind==AH_MOD_SCORE) && hits[hit_count-1].kind==kind) {
        vrect_t *prev=&hits[hit_count-1].rect;
        if (x==prev->x+scr_present.x && w==prev->width && y==prev->y+scr_present.y+prev->height) {
            prev->height+=h;
            return;
        }
    }
    if (hit_count==hit_capacity) {
        hit_capacity+=16;
        hits=Z_Realloc(hits,hit_capacity*sizeof(*hits));
    }
    hits[hit_count].rect=(vrect_t){x-scr_present.x,y-scr_present.y,w,h};
    hits[hit_count++].kind=kind;
}

void AH_PickBox(arena_widget_t kind,vrect_t r,int width,int height)
{
    if (!AH_Picking() || width<=0 || height<=0 || r.width<=0 || r.height<=0) return;
    if (r.x>=width || r.y>=height || r.x<=-r.width || r.y<=-r.height) return;
    float sx=(float)scr_present.width/width, sy=(float)scr_present.height/height;
    // The legacy demo bar reserves rows without rescaling the world HUD.
    if (height*sx < scr_present.height-2) sy=sx;
    int x=Q_rint(max(0,r.x)*sx), y=Q_rint(max(0,r.y)*sy);
    int w=Q_rint(min(width,(int64_t)r.x+r.width)*sx)-x;
    int h=Q_rint(min(height,(int64_t)r.y+r.height)*sy)-y;
    AH_PickWindow(kind,(vrect_t){x+scr_present.x,y+scr_present.y,w,h});
}

void AH_PickText(vrect_t r,bool timer)
{
    AH_PickBox(timer ? AH_TIMERS : AH_DRAW_TEXT,r,drawn_w,drawn_h);
}

int AH_PickCount(void)
{
    return hit_count;
}

arena_widget_t AH_PickKind(int id)
{
    if (id<0 || id>=AH_PickCount()) return AH_KIND_COUNT;
    return hits[id].kind;
}

void AH_BeginDraw(void)
{
    match_info=kit_match();
    hit_count=0;
    drawn_footer=0;
    drawn_pickup=(vrect_t){0};
    memset(drawn,0,sizeof(drawn));
    if (!ed.active) measured_kit_gap=0;
}

static bool scaled_rect(vrect_t r,int w,int h,int width,int height,vrect_t *out)
{
    if (w<=0 || h<=0 || r.width<=0 || r.height<=0) return false;
    float sx=(float)width/w, sy=(float)height/h;
    *out=(vrect_t){Q_rint(r.x*sx),Q_rint(r.y*sy),max(1,Q_rint(r.width*sx)),max(1,Q_rint(r.height*sy))};
    return true;
}

bool AH_PickRect(int id,int width,int height,vrect_t *out)
{
    return id>=0 && id<hit_count &&
        scaled_rect(hits[id].rect,scr_present.width,scr_present.height,width,height,out);
}

// Gameplay collision avoidance needs the two arena rows even outside the picker.
bool AH_PanelRect(int id,int width,int height,vrect_t *out)
{
    return id>=0 && id<AH_COUNT && scaled_rect(drawn[id],drawn_w,drawn_h,width,height,out);
}

static qhandle_t kit_art[LO_COUNT];
static bool art_ready[LO_COUNT], art_bitmap[LO_COUNT];

void AH_RegisterMedia(void)
{
    memset(art_ready,0,sizeof(art_ready));
    memset(art_bitmap,0,sizeof(art_bitmap));
    memset(kit_art,0,sizeof(kit_art));
}

static qhandle_t kit_picture(int i)
{
    if (art_ready[i]) return kit_art[i];
    art_ready[i]=true;
    char path[MAX_QPATH];
    if (i && i!=LO_HAND) {
        Q_snprintf(path,sizeof(path),"models/weapons/g_%s/tris.md2",weapons[i].model);
        // Warmup gear need not exist as a map entity. Use the same
        // pickup art even when the server omitted its world model.
        kit_art[i]=R_RegisterPickupIcon(R_RegisterModel(path));
        if (kit_art[i]) return kit_art[i];
    }
    Q_snprintf(path,sizeof(path),"pics/%s.pcx",weapons[i].icon);
    art_bitmap[i]=true;
    kit_art[i]=R_RegisterImage(path,IT_SPRITE,IF_OPTIONAL);
    return kit_art[i];
}

static uint32_t faded(uint32_t color,float alpha)
{
    color_t c={.u32=color};
    c.u8[3]=Q_rint(c.u8[3]*Q_clipf(alpha,0,1));
    return c.u32;
}

static void kit_mark(qhandle_t pic,int glyph,float x,float y,float w,float h,uint32_t color,float alpha)
{
    if (alpha<=0) return;
    float d=max(.7f,h*.05f);
    R_SetColor(faded(MakeColor(0,0,0,225),alpha));
    R_DrawArenaIcon(pic,glyph,x+d,y+d,w,h);
    R_DrawArenaIcon(pic,glyph,x-d*.55f,y-d*.5f,w,h);
    R_SetColor(faded(color,alpha));
    R_DrawArenaIcon(pic,glyph,x,y,w,h);
}

// Fit by visible ink, not by the typeface's line spacing. Keep the same
// baseline and column width for every digit as the numbers change.
typedef struct {
    qhandle_t marks, classic;
    int mode;
    custom_font_glyph_t digits[10];
    float top, bottom, width;
} kit_face_t;

static void kit_prepare(kit_face_t *face)
{
    face->mode=kit_font->integer;
    if (face->mode!=2 && face->mode!=3) return;
    for (int i=0;i<10;i++) {
        custom_font_glyph_t *g=&face->digits[i];
        if (!CustomFont_GetGlyph(CUSTOM_FONT_LOADOUT,'0'+i,100,g) || g->w<=0 || g->h<=0) {
            face->mode=4;
            return;
        }
        if (!i || g->y<face->top) face->top=g->y;
        face->bottom=max(face->bottom,g->y+g->h);
        face->width=max(face->width,g->w);
    }
}

static void kit_digits(const kit_face_t *face,float x,float y,float h,int value,uint32_t color,float alpha)
{
    if (alpha<=0) return;
    char s[8];
    if (value<0) Q_strlcpy(s,value==-2?"*":"-",sizeof(s));
    else Q_snprintf(s,sizeof(s),"%d",min(9999,value));
    int len=strlen(s);
    float step=h*(len>3 ? .615f : .805f);
    x-=len*step*.5f;
    for (int i=0;i<len;i++,x+=step) {
        int n=s[i]=='*'?11:s[i]=='-'?10:s[i]-'0';
        if (n>=10 || face->mode<0 || face->mode>3) {
            kit_mark(face->marks,n,x-.025f*step,y,step*1.05f,h,color,alpha);
            continue;
        }
        for (int shadow=1;shadow>=0;shadow--) {
            float d=shadow ? max(.7f,h*.05f) : 0;
            R_SetColor(faded(shadow ? MakeColor(0,0,0,225) : color,alpha));
            float dx=x+d, dy=y+d;
            if (face->mode>=2) {
                const custom_font_glyph_t *g=&face->digits[n];
                float sy=h*.85f/(face->bottom-face->top);
                float sx=min(sy,step*.91f/face->width);
                R_DrawStretchPicUV(dx+(step-g->w*sx)*.5f,dy+.075f*h+(g->y-face->top)*sy,
                                   g->w*sx,g->h*sy,g->s1,g->t1,g->s2,g->t2,g->atlas);
            } else if (face->mode==1) {
                IFaceFont_DrawRoleByte(CUSTOM_FONT_LOADOUT,Q_rint(dx),Q_rint(dy),s[i],
                                       max(1,Q_rint(step)),max(1,Q_rint(h)),face->classic);
            } else {
                float u=(s[i]&15)/16.f, v=(s[i]>>4)/16.f;
                R_DrawStretchPicUV(dx,dy,step,h,u,v,u+.0625f,v+.0625f,face->classic);
            }
        }
    }
}

static bool overlaps(vrect_t a,vrect_t b)
{
    return a.x<b.x+b.width && a.y<b.y+b.height && b.x<a.x+a.width && b.y<a.y+a.height;
}

// Resolve only after both profile anchors have been applied. Scaling the
// two rows independently can otherwise consume their entire gap. Leave the
// saved anchors untouched so reducing scale restores the user's layout.
// Live timers can use independent coordinates, including split strips.
// Only displace a strip covered by the player. Keep its saved anchor intact.
void AH_FitTimerStrip(int w,int h,int pw,int ph,int *x,int *y)
{
    if (!drawn_footer || w!=drawn_w || h!=drawn_h || *y+ph<=h-drawn_footer) return;
    vrect_t r={*x,max(0,h-drawn_footer-ph),pw,ph};
    const vrect_t occupied[]={drawn[AH_STATUS],drawn[AH_LOADOUT],drawn_pickup};
    int left=w,right=0,top=h;
    bool covered=false;
    for (int i=0;i<q_countof(occupied);i++) {
        vrect_t panel=occupied[i];
        if (panel.width<=0 || panel.height<=0) continue;
        if (overlaps(r,panel)) covered=true;
        left=min(left,panel.x);
        right=max(right,panel.x+panel.width);
        top=min(top,panel.y);
    }
    if (covered) {
        if (right+4+pw<=w && (left<4+pw || *x+pw/2>=w/2))
            r.x=right+4;
        else if (left>=4+pw)
            r.x=left-4-pw;
        else
            r.y=max(0,top-4-ph);
    }
    *x=r.x;
    *y=r.y;
}

static void kit_separate(vrect_t *status,vrect_t *bar,int gap)
{
    vrect_t padded=*status;
    padded.height+=gap;
    if (!overlaps(padded,*bar)) return;
    status->y=max(0,bar->y-padded.height);
    // At the top edge only, move the bar down by the missing space.
    bar->y=max(bar->y,padded.height);
}

// Keep the clock and the observed player attached to the health row.
// Collapse to two lines before shrinking the type for a narrow viewport.
typedef struct {
    const char *label[4];
    int cells[4], group[2], cw,ch,pad,width,height,score_cells;
    bool wrap;
} kit_banner_t;

static kit_banner_t kit_banner(int available,int height)
{
    kit_banner_t b={0};
    if (match_info.free_camera) {
        b.label[0]=SCR_ArenaRussian() ? "Свободная камера" : "Free camera";
    } else if (match_info.chase) {
        b.label[0]=SCR_ArenaRussian() ? "Наблюдение" : "Spectating";
        b.label[1]=match_info.chase;
    }
    b.label[2]=match_info.phase;
    b.label[3]=match_info.clock;
    if (SCR_ArenaRussian() && b.label[2]) {
        static const char *const phase[][2]={
            {"Match","Матч"},{"Warmup","Разминка"},{"Countdown","Отсчёт"},
            {"Overtime","Овертайм"},{"Match End","Матч окончен"}
        };
        for (int i=0;i<q_countof(phase);i++)
            if (!Q_stricmp(b.label[2],phase[i][0])) b.label[2]=phase[i][1];
    }
    for (int i=0;i<4;i++) {
        b.cells[i]=SCR_ArenaLabel(0,0,0,0,b.label[i],false,0);
        if (b.cells[i]) b.group[i/2]+=b.cells[i]+(i%2 && b.cells[i-1]);
    }
    int cells=b.group[0]+b.group[1];
    if (!cells) return b;
    int cw=max(1,Q_rint(height*(kit_font->integer==0 ? 1.f : .68f)));
    if (b.group[0] && b.group[1]) {
        b.wrap=(cells+5)*cw>available;
        cells=b.wrap ? max(b.group[0],b.group[1]) : cells+3;
    }
    if (match_info.scores) {
        b.score_cells=SCR_ArenaLabel(0,0,0,0,match_info.score,false,0);
        cells=max(cells,b.score_cells);
    }
    b.cw=min(cw,available/(cells+2));
    if (b.cw<1) return b;
    b.ch=max(1,Q_rint(height*(float)b.cw/cw));
    b.pad=max(1,b.ch/4);
    b.width=(cells+2)*b.cw;
    b.height=b.ch+2*b.pad+(b.wrap ? b.ch+b.pad : 0);
    if (b.score_cells) b.height+=b.ch+b.pad;
    return b;
}

static void kit_banner_draw(const kit_banner_t *b,int cx,int y,float a)
{
    if (!b->height || a<=0) return;
    int x=cx-b->width/2;
    R_DrawFill32(x,y,b->width,b->height,faded(colors[AC_PANEL],a*.78f));
    int first=b->group[0]+b->group[1]+(b->group[0] && b->group[1] ? 3 : 0);
    x=cx-first*b->cw/2;
    y+=b->pad;
    if (b->score_cells) {
        SCR_ArenaLabel(cx-b->score_cells*b->cw/2,y,b->cw,b->ch,match_info.score,
                       kit_font->integer==0,faded(colors[AC_TEXT],a));
        y+=b->ch+b->pad;
    }
    for (int group=0;group<2;group++) {
        if (!b->group[group]) continue;
        if (b->wrap) {
            x=cx-b->group[group]*b->cw/2;
            if (group && b->group[0]) y+=b->ch+b->pad;
        } else if (group && b->group[0]) {
            R_DrawFill32(x+b->cw+b->cw/2,y,max(1,b->cw/8),b->ch,faded(colors[AC_ACCENT],a));
            x+=3*b->cw;
        }
        for (int i=2*group;i<2*group+2;i++) {
            if (!b->cells[i]) continue;
            if (i%2 && b->cells[i-1]) x+=b->cw;
            uint32_t ink=colors[i%2 ? AC_TEXT : AC_ACCENT];
            SCR_ArenaLabel(x,y,b->cw,b->ch,b->label[i],kit_font->integer==0,faded(ink,a));
            x+=b->cells[i]*b->cw;
        }
    }
}

// Present pickups in the same HUD coordinate space as the player's rows.
// Keep the original mod renderer as fallback if the arena panel isn't drawn.
static const char *kit_pickup_label(const char *text)
{
    if (!SCR_ArenaRussian()) return text;
    static const char *const ru[]={"Дробь","Пули","Гранаты","Ракеты","Ячейки","Снаряды рейла"};
    int p=pool_id(text);
    if (p>=0) return ru[p];
    static const char *const guns[]={"Бластер","Дробовик","Супердробовик","Пулемёт","Чейнган",
        "Гранаты","Гранатомёт","Ракетница","Гипербластер","Рейлган","BFG10K"};
    int gun=weapon_id(text);
    if (gun>=0) return guns[gun];
    static const char *const other[][2]={
        {"Ammo Pack","Рюкзак"},{"Bandolier","Патронташ"},{"Combat Armor","Жёлтая броня"},
        {"Body Armor","Красная броня"},{"Jacket Armor","Зелёная броня"},{"Armor Shard","Осколок брони"},
        {"Mega Health","Мегаздоровье"},{"Health","Здоровье"},{"Stimpack","Стимулятор"},
        {"Health +10","Здоровье +10"},{"Health +25","Здоровье +25"}
    };
    for (int i=0;i<q_countof(other);i++)
        if (!Q_stricmp(text,other[i][0])) return other[i][1];
    return text;
}

bool AH_DrawPickup(int w,int h,qhandle_t icon,const char *name)
{
    if (demo_view && !demo_follow && (cl.frame.ps.stats[STAT_LAYOUTS]&LAYOUTS_LAYOUT))
        return true;
    vrect_t r=drawn[AH_STATUS];
    if (!AH_ReplacesStatus() || !r.width || !name || !*name || match_info.free_camera)
        return false;
    const char *text=kit_pickup_label(name);
    int cells=SCR_ArenaLabel(0,0,0,0,text,false,0);
    int ch=Q_clip(Q_rint(h/48.f*Q_clipf(kit_scale->value,.6f,2)*Q_clipf(kit_text->value,.6f,2)),6,max(6,h/24));
    int cw=min(max(1,Q_rint(ch*(kit_font->integer==0 ? 1.f : .68f))),w/(cells+6));
    if (!cw) return false;
    int pad=max(2,ch/4), side=icon ? ch+pad : 0;
    int width=cells*cw+side+2*pad, height=ch+2*pad;
    int cx=r.x+r.width/2;
    vrect_t p={Q_clip(cx-width/2,0,max(0,w-width)),r.y-height-pad,width,height};
    // When the transport panel lifts the kit, park the pickup next to
    // the banner instead of covering the crosshair in the middle.
    vrect_t center={w/2-h/16,h/2-h/16,h/8,h/8};
    if (p.y<0 || overlaps(p,drawn[AH_LOADOUT]) || overlaps(p,center)) {
        vrect_t side_box={r.x+r.width+pad,r.y,width,height};
        if (side_box.x+width>w) side_box.x=r.x-width-pad;
        if (side_box.x>=0 && side_box.y+height<=h && !overlaps(side_box,drawn[AH_LOADOUT]))
            p=side_box;
        else if (p.y<0 || overlaps(p,drawn[AH_LOADOUT])) return false;
    }
    uint32_t saved=R_GetColor();
    float a=Q_clipf(opacity[AH_STATUS]->value,0,1);
    R_DrawFill32(p.x,p.y,width,height,faded(colors[AC_PANEL],a*.78f));
    if (icon) {
        R_SetColor(faded(U32_WHITE,a*Q_clipf(kit_icon_alpha->value,0,1)));
        R_DrawStretchPic(p.x+pad,p.y+pad,ch,ch,icon);
    }
    SCR_ArenaLabel(p.x+pad+side,p.y+pad,cw,ch,text,kit_font->integer==0,
                   faded(colors[AC_ACCENT],a*Q_clipf(kit_text_alpha->value,0,1)));
    drawn_pickup=p;
    AH_PickBox(AH_PICKUP,p,w,h);
    R_SetColor(saved);
    return true;
}

static cvar_t *scr_loadout_rail_warn, *scr_loadout_rail_damage;
static cvar_t *scr_loadout_ammo_warn, *scr_loadout_ammo_shots;

// The rail deals normal damage. Match the stock armor cap and rounding.
// A power shield, an unknown icon or an active protection effect needs
// more information than the ordinary HUD supplies.
static bool kit_rail_lethal(int hp, int armor, bool *known)
{
    *known = false;
    if (!scr_loadout_rail_warn->integer || hp <= 0) return hp <= 25;
    int damage = Q_clip(scr_loadout_rail_damage->integer, 10, 250);
    int save = 0;
    const char *timer = stat_icon(STAT_TIMER_ICON);
    if (timer && !Q_stricmp(timer, "p_invulnerability")) return false;
    if (armor > 0) {
        const char *icon = stat_icon(STAT_ARMOR_ICON);
        float fraction;
        if (!icon) return hp <= 25;
        if (!Q_stricmp(icon,"i_jacketarmor")) fraction = .30f;
        else if (!Q_stricmp(icon,"i_combatarmor")) fraction = .60f;
        else if (!Q_stricmp(icon,"i_bodyarmor")) fraction = .80f;
        else return hp <= 25;
        save = min(armor, (int)ceilf(fraction * damage));
    }
    *known = true;
    return hp <= damage - save;
}

static bool kit_ammo_low(int weapon, int amount)
{
    if (!scr_loadout_ammo_warn->integer || amount <= 0) return amount == 0;
    int cost = weapon == LO_BFG ? 50 : weapon == LO_SSG ? 2 : weapon == LO_CHAINGUN ? 3 : 1;
    return amount / cost <= Q_clip(scr_loadout_ammo_shots->integer,1,20);
}

static void kit_draw(int w,int h,qhandle_t font,int footer)
{
    if (!AH_LoadoutActive() || w<=0 || h<=0 || h-footer<16) return;
    float status_alpha=Q_clipf(opacity[AH_STATUS]->value,0,1);
    float row_alpha=Q_clipf(opacity[AH_LOADOUT]->value,0,1);
    float ia=Q_clipf(kit_icon_alpha->value,0,1), ta=Q_clipf(kit_text_alpha->value,0,1);
    if ((status_alpha<=0 && row_alpha<=0) || (ia<=0 && ta<=0)) return;
    int slots[LO_COUNT+1];
    // Keep the normal stack height and saved anchors when the camera is
    // detached, but draw and expose only the actual banner to the picker.
    bool camera=match_info.free_camera;
    if (camera && (status_alpha<=0 || ta<=0)) return;
    int count=camera ? 1 : kit_slots(slots);
    if (match_info.ammo) slots[count++]=LO_COUNT;
    kit_face_t face={.marks=R_ArenaMarks(),.classic=font};
    if (!face.marks) return;
    if (ta>0) kit_prepare(&face);
    update_palette(kit_theme,kit_custom);
    // Theme colors supply RGB. Opacity belongs to the two layers and rows.
    for (int i=0;i<AC_COUNT;i++) colors[i]|=0xff000000u;
    int available=w-2*left_margin(w,h);
    float icons=Q_clipf(kit_icons->value,.6f,2), text=Q_clipf(kit_text->value,.6f,2);
    float si=26*icons, st=31*text, status_h=max(si,st)+1;
    int value[2]={max(0,cl.frame.ps.stats[STAT_HEALTH]),max(0,cl.frame.ps.stats[STAT_ARMOR])};
    if (kit.dead) value[0]=0;
    float span[2];
    for (int i=0;i<2;i++)
        span[i]=st*(value[i]<10 ? .805f : value[i]<100 ? 1.61f : 2.46f);
    float status_w=si*2+span[0]+span[1]+15;
    float slot=30*icons+37*text+3, slot_h=max(22*icons,15*text)+6;
    int reserve=!replace_status->integer ? min(h/3,54) : 0;
    float s=min(h/540.f*Q_clipf(kit_scale->value,.6f,2),available/status_w);
    s=min(s,(h-max(reserve,footer))/(status_h+slot_h+20));
    kit_banner_t banner={0};
    int head=0;
    if (ta>0 && status_alpha>0 && (match_info.phase || match_info.clock || match_info.chase || camera)) {
        int ch=Q_clip(Q_rint(12*s*text),min(8,max(1,h/24)),max(1,h/24));
        banner=kit_banner(min(available,w*3/4),ch);
        if (banner.height) {
            head=banner.height+max(2,banner.ch/3);
            // The default stack should stay below the reticle even with
            // maximum icon and text multipliers. Keep manual anchors free.
            int room=h-max(reserve,footer);
            if (active_layout()<0 && !footer) room=min(room,Q_rint(h*.46f)-reserve);
            if (room<=head+4) return;
            s=min(s,(room-head)/(status_h+slot_h+20));
        }
    }
    float row=min(s,available/(slot*max(1,count)));
    int row_h=Q_rint(slot_h*row), bottom=max(footer,reserve+Q_rint(12*s));
    int row_y=h-bottom-row_h;
    // Extra width belongs to gaps between groups. Keep aspect ratios,
    // cell hit areas, the active highlight and the scale of the glyphs.
    float spread=Q_clipf(kit_width->value,1,3);
    bool show_bar=count>0 && row_alpha>0;
    int base_row=Q_rint(slot*row*count);
    int rw=count>1 ? min(available,Q_rint(slot*row*count*spread)) : base_row;
    vrect_t bar={(w-rw)/2,row_y,rw,row_h};
    if (show_bar)
        panel_position(AH_LOADOUT,w,h,rw,row_h,&bar.x,&bar.y,footer);
    if (status_alpha>0) {
        int base_width=Q_rint(status_w*s);
        int sw=min(available,Q_rint(status_w*s*spread)), sh=Q_rint(status_h*s);
        int gap=max(1,Q_rint(6*s));
        int group_w=max(sw,banner.width);
        vrect_t status={(w-group_w)/2,(show_bar?row_y-gap:h-bottom)-sh-head,group_w,sh+head};
        panel_position(AH_STATUS,w,h,group_w,sh+head,&status.x,&status.y,footer);
        if (show_bar) {
            kit_separate(&status,&bar,gap);
            if (!ed.active) measured_kit_gap=gap;
        }
        drawn[AH_STATUS]=status;
        kit_banner_draw(&banner,status.x+group_w/2,status.y,status_alpha*ta);
        if (camera) {
            drawn[AH_STATUS]=(vrect_t){status.x+group_w/2-banner.width/2,status.y,banner.width,banner.height};
            return;
        }
        int sy=status.y+head;
        float x=status.x+(group_w-sw)/2;
        bool known;
        bool lethal=kit_rail_lethal(value[0],value[1],&known);
        for (int i=0;i<2;i++) {
            if (i) x+=sw-base_width;
            uint32_t mark=colors[i?AC_ACCENT:AC_HEALTH];
            uint32_t ink=colors[AC_TEXT];
            if (lethal && (!i || (known && value[i]>0))) ink=mark=colors[AC_LOSS];
            kit_mark(face.marks,12+i,x,sy+(sh-si*s)*.5f,si*s,si*s,mark,status_alpha*ia);
            x+=(si+2)*s;
            kit_digits(&face,x+span[i]*.5f*s,sy+(sh-st*s)*.5f,st*s,value[i],ink,status_alpha*ta);
            x+=(span[i]+11)*s;
        }
    }
    if (!show_bar) return;
    drawn[AH_LOADOUT]=bar;
    int rx=bar.x;
    row_y=bar.y;
    static const byte tint[LO_COUNT] = {
        AC_RESERVE, AC_TEXT, AC_RESERVE, AC_ACCENT, AC_RESERVE, AC_HEALTH,
        AC_HEALTH, AC_LOSS, AC_ACCENT, AC_ACCENT, AC_HEALTH
    };
    float cy=row_y+row_h*.5f;
    for (int j=0;j<count;j++) {
        int i=slots[j];
        int x=rx+Q_rint(j*slot*row);
        if (count>1) x+=Q_rint((rw-base_row)*(float)j/(count-1));
        if (kit.current==i || i==LO_COUNT) {
            int width=Q_rint((slot-1)*row), line=max(1,Q_rint(1.7f*row));
            float a=row_alpha*max(ia,ta);
            R_DrawFill32(x,row_y,width,row_h,faded(colors[AC_PANEL],a));
            R_DrawFill32(x,row_y+row_h-line,width,line,faded(colors[AC_RESERVE],a));
        }
        float unit=icons*row, cx=x+15*unit;
        if (i==LO_COUNT) {
            // Use the ordinary picture path for packed status icons.
            int side=max(1,Q_rint(21*unit));
            if (ia>0) {
                R_SetColor(faded(U32_WHITE,row_alpha*ia));
                R_DrawStretchPic(Q_rint(cx-side*.5f),Q_rint(cy-side*.5f),side,side,match_info.ammo);
            }
            int amount=max(0,cl.frame.ps.stats[STAT_AMMO]);
            float size=15*row*text;
            kit_digits(&face,x+30*unit+1.23f*size,cy-.5f*size,size,amount,
                       colors[kit_ammo_low(kit.current,amount) ? AC_LOSS : AC_TEXT],row_alpha*ta);
            continue;
        }
        qhandle_t art=ia>0 && i && i!=LO_HAND ? kit_picture(i) : 0;
        uint32_t ink=colors[tint[i]];
        if (art) {
            int iw,ih;
            R_GetPicSize(&iw,&ih,art);
            float f=min(28*unit/max(1,iw),22*unit/max(1,ih));
            // Some HUD packs use a fully opaque tile. Tinting its alpha
            // silhouette would turn the entire picture into a solid box.
            kit_mark(art,art_bitmap[i] ? -1 : -2,cx-iw*f*.5f,cy-ih*f*.5f,iw*f,ih*f,
                     art_bitmap[i] ? U32_WHITE : ink,row_alpha*ia);
        } else {
            kit_mark(face.marks,i==LO_HAND?15:14,cx-10*unit,cy-11*unit,20*unit,22*unit,ink,row_alpha*ia);
        }
        int p=weapons[i].pool;
        int n=p<0 ? -2 : kit.ammo[p];
        uint32_t color=kit_ammo_low(i,n) ? colors[AC_LOSS] : colors[AC_TEXT];
        float size=15*row*text;
        kit_digits(&face,x+30*unit+1.23f*size,cy-.5f*size,size,n,color,row_alpha*ta);
    }
}

static cvar_t *scr_fight_x, *scr_fight_y, *scr_fight_scale, *scr_fight_alpha, *scr_fight_theme, *scr_fight_color;
static void fight_draw(int w, int h)
{
    if (!CL_FightEnabled()) return;
    char text[64];
    if (!CL_FightResult(text,sizeof(text))) {
        if (!(cls.key_dest & KEY_MENU) || AH_Picking()) return;
        Q_strlcpy(text,"RG  3/5  ~60%",sizeof(text));
    }
    float alpha=Q_clipf(scr_fight_alpha->value,0,1);
    if (!alpha || w<40 || h<16) return;
    float scale=Q_clipf(scr_fight_scale->value,.5f,3);
    int cw=min((w-10)/(int)strlen(text),Q_rint(8*scale));
    int ch=min(h-6,Q_rint(12*scale));
    if (cw<2 || ch<4) return;
    int width=cw*(int)strlen(text)+10, height=ch+6;
    int x=Q_rint((w-width)*Q_clip(scr_fight_x->integer,0,100)*.01f);
    int y=Q_rint((h-height)*Q_clip(scr_fight_y->integer,0,100)*.01f);
    vrect_t box={x,y,width,height};
    // Match the Arena status label. Keep just a glyph shadow over the world.
    color_t ink={.u32=MakeColor(242,223,135,255)};
    uint32_t accent;
    if (scr_fight_theme->integer) {
        update_palette(kit_theme,kit_custom);
        ink.u32=colors[AC_TEXT] | 0xff000000u;
        accent=colors[AC_ACCENT] | 0xff000000u;
    } else {
        SCR_ParseColor(scr_fight_color->string,&ink);
        accent=ink.u32;
    }

    bool classic=kit_font->integer==0;
    int offset=max(1,ch/12);
    x+=5; y+=3;
    SCR_ArenaLabel(x+offset,y+offset,cw,ch,text,classic,faded(MakeColor(0,0,0,210),alpha));
    char *weapon_end=strchr(text,' '), *percent=strchr(text,'~');
    const char *score=text;
    if (weapon_end && percent && weapon_end<percent) {
        *weapon_end=0;
        SCR_ArenaLabel(x,y,cw,ch,text,classic,faded(accent,alpha));
        SCR_ArenaLabel(x+(percent-text)*cw,y,cw,ch,percent,classic,faded(accent,alpha));
        *percent=0;
        score=weapon_end+1;
        x+=(score-text)*cw;
    }
    SCR_ArenaLabel(x,y,cw,ch,score,classic,faded(ink.u32,alpha));
    AH_PickBox(AH_FIGHT,box,w,h);
}

void AH_Draw(int w,int h,qhandle_t font,bool status,int footer)
{
    if (!cl.frame.valid || cls.state!=ca_active || w<=0 || h<=0) return;
    drawn_w=w;
    drawn_h=h;
    drawn_footer=footer;
    uint32_t saved=R_GetColor();
    // A real MVD scoreboard or channel menu is a foreground panel.
    // The follow caption is the only MVD layout replaced by our banner.
    if (demo_view && !demo_follow && (cl.frame.ps.stats[STAT_LAYOUTS]&LAYOUTS_LAYOUT))
        return;
    if (status) {
        kit_draw(w,h,font,footer);
        if (AH_Picking()) {
            AH_PickBox(AH_STATUS,drawn[AH_STATUS],w,h);
            AH_PickBox(AH_LOADOUT,drawn[AH_LOADOUT],w,h);
        }
    }
    if (status) fight_draw(w,h-footer);
    for (int i=0;meter.live && i<=AH_ROUTE;i++) {
        if ((!i && !motion->integer) || (i==AH_VITALS && (!vitals->integer || (status && AH_LoadoutActive()))) ||
            (i==AH_ROUTE && !local_training())) continue;
        float a=Q_clipf(opacity[i]->value,0,1);
        if (a<=0) continue;
        vrect_t r=placeholders[i];
        if (w<r.width || h-footer<r.height) continue;
        r.x=min(r.x,w-r.width);
        r.y=min(r.y,h-footer-r.height);
        panel_position(i,w,h,r.width,r.height,&r.x,&r.y,footer);
        drawn[i]=r;
        AH_PickBox(i,r,w,h);
        update_palette(theme_colors,custom);
        for (int j=0;j<AC_COUNT;j++) colors[j]=faded(colors[j],a);
        R_SetColor(colors[AC_TEXT]);
        R_DrawFill32(r.x,r.y,r.width,r.height,colors[AC_PANEL]);
        R_DrawFill32(r.x,r.y,2,r.height,LINE_COLOR);
        if (i==AH_SPEED) speed_draw(r.x+6,r.y+4,font);
        else if (i==AH_VITALS) vitals_draw(r.x+6,r.y+5,font,a);
        else route_draw(r.x+6,r.y+6,font);
    }
    R_SetColor(saved);
}

bool AH_Editing(void) { return ed.active; }
void AH_EditClose(void) { ed.active=false; ed.drag=-1; }

static void edit_f(void)
{
    if (active_layout()<0) {
        Com_Printf("Select a HUD layout profile first (scr_layout_profile 1..3).\n");
        return;
    }
    if (!(Key_GetDest() & KEY_MENU)) UI_OpenMenu(UIMENU_DEFAULT);
    if (!(Key_GetDest() & KEY_MENU)) return;
    CL_EsportsEditorClose();
    memset(&ed,0,sizeof(ed));
    ed.active=true;
    ed.drag=-1;
}

static void reset_f(void)
{
    int s=active_layout();
    if (s>=0) for (int i=0;i<AH_COUNT;i++)
        Cvar_SetInteger(layout[s][i],-1,FROM_MENU);
}

void AH_EditMouse(int cx,int cy)
{
    float scale=SCR_GetHudScale();
    ed.x=Q_rint(cx*scale);
    ed.y=Q_rint(cy*scale);
    if (ed.drag<0) return;
    vrect_t *r=&ed.rect[ed.drag];
    int l=left_margin(ed.w,ed.h), end=ed.w-l;
    if (ed.drag==AH_TIMERS) end=min(end,ed.w-LiveIT_ModColumnWidth(ed.w,ed.h)-4);
    l=min(l,max(0,end-r->width));
    int dx=max(0,end-l-r->width),dy=max(0,ed.h-r->height);
    int x=Q_clip(ed.x-ed.dx-l,0,dx), y=Q_clip(ed.y-ed.dy,0,dy);
    if (abs(x-dx/2)<5) x=dx/2;
    if (abs(y-dy/2)<5) y=dy/2;
    r->x=l+x; r->y=y;
}

void AH_EditKey(int key,bool down,bool inside)
{
    int slot=active_layout();
    if (slot<0 || (down && (key==K_ESCAPE || key==K_MOUSE2 || key==K_ENTER || key==K_KP_ENTER))) {
        AH_EditClose();
        return;
    }
    if (key!=K_MOUSE1) return;
    if (down && inside) {
        for (int i=AH_COUNT-1;i>=0;i--) {
            vrect_t r=ed.rect[i];
            if (ed.x>=r.x && ed.y>=r.y && ed.x<r.x+r.width && ed.y<r.y+r.height) {
                ed.drag=i; ed.dx=ed.x-r.x; ed.dy=ed.y-r.y;
                break;
            }
        }
    } else if (!down && ed.drag>=0) {
        vrect_t r=ed.rect[ed.drag];
        int l=left_margin(ed.w,ed.h), end=ed.w-l;
        if (ed.drag==AH_TIMERS) end=min(end,ed.w-LiveIT_ModColumnWidth(ed.w,ed.h)-4);
        l=min(l,max(0,end-r.width));
        int x=Q_rint(10000.f*(r.x-l)/max(1,end-l-r.width));
        int y=Q_rint(10000.f*r.y/max(1,ed.h-r.height));
        Cvar_SetInteger(layout[slot][ed.drag],Q_clip(x,0,10000)+10001*Q_clip(y,0,10000),FROM_MENU);
        ed.drag=-1;
    }
}

void AH_EditDraw(qhandle_t font)
{
    float scale=SCR_GetHudScale();
    if (scale<=0 || active_layout()<0) { AH_EditClose(); return; }
    R_SetScale(scale);
    update_palette(theme_colors,custom);
    uint32_t saved=R_GetColor();
    R_SetColor(colors[AC_TEXT]);
    int w=Q_rint(scr_present.width*scale),h=Q_rint(scr_present.height*scale);
    if (w!=ed.w || h!=ed.h) ed.drag=-1;
    ed.w=w; ed.h=h;
    R_DrawFill32(0,0,w,h,(colors[AC_PANEL]&0xffffffu)|(140u<<24));
    int m=left_margin(w,h);
    R_DrawFill32(w/2,0,1,h,LINE_COLOR);
    R_DrawFill32(0,h/2,w,1,LINE_COLOR);
    R_DrawFill32(m,0,1,h,LINE_COLOR);
    R_DrawFill32(w-m-1,0,1,h,LINE_COLOR);
    int col=LiveIT_ModColumnWidth(w,h);
    vrect_t reserved={w-col,0,col,min(h,80)};
    if (col) R_DrawFill32(w-col,0,col,reserved.height,(colors[AC_RESERVE]&0xffffffu)|(135u<<24));
    for (int i=0;i<AH_COUNT;i++) {
        if (i==ed.drag) continue;
        vrect_t r=placeholders[i];
        if (measured[i].w && measured[i].h) {
            vrect_t source=measured[i].rect;
            float sx=(float)w/measured[i].w, sy=(float)h/measured[i].h;
            r=(vrect_t){Q_rint(source.x*sx),Q_rint(source.y*sy),
                        Q_rint(source.width*sx),Q_rint(source.height*sy)};
        }
        r.width=min(w,r.width);
        r.height=min(h,r.height);
        AH_Position(i,w,h,r.width,r.height,&r.x,&r.y);
        ed.rect[i]=r;
    }
    if (ed.drag!=AH_STATUS && ed.drag!=AH_LOADOUT && measured_kit_gap>0 &&
        measured[AH_STATUS].h>0 && measured[AH_LOADOUT].h>0) {
        int gap=max(1,Q_rint(measured_kit_gap*(float)h/measured[AH_STATUS].h));
        kit_separate(&ed.rect[AH_STATUS],&ed.rect[AH_LOADOUT],gap);
    }
    for (int k=0;k<=AH_COUNT;k++) {
        if (k==ed.drag || (k==AH_COUNT && ed.drag<0)) continue;
        int i=k==AH_COUNT ? ed.drag : k;
        vrect_t r=ed.rect[i];
        bool clash=col && overlaps(r,reserved);
        for (int j=0;j<AH_COUNT;j++) if (i!=j && overlaps(r,ed.rect[j])) clash=true;
        R_DrawFill32(r.x,r.y,r.width,r.height,(colors[AC_PANEL]&0xffffffu)|(228u<<24));
        R_DrawFill32(r.x,r.y,r.width,2,clash ? LOSS_COLOR : ed.drag==i ? PLUS_COLOR : LINE_COLOR);
        R_DrawString(r.x+6,r.y+max(0,min(7,r.height-8)),0,max(0,(r.width-8)/8),labels[i],font);
    }
    R_SetColor(saved);
    R_SetScale(1);
}

void AH_Init(void)
{
    scr_loadout_rail_warn = Cvar_Get("scr_loadout_rail_warn", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    scr_loadout_rail_damage = Cvar_Get("scr_loadout_rail_damage", "100", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    scr_loadout_ammo_warn = Cvar_Get("scr_loadout_ammo_warn", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    scr_loadout_ammo_shots = Cvar_Get("scr_loadout_ammo_shots", "3", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    scr_fight_x = Cvar_Get("scr_fight_x", "50", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    scr_fight_y = Cvar_Get("scr_fight_y", "65", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    scr_fight_scale = Cvar_Get("scr_fight_scale", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    scr_fight_alpha = Cvar_Get("scr_fight_alpha", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    scr_fight_theme = Cvar_Get("scr_fight_theme", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    scr_fight_color = Cvar_Get("scr_fight_color", "#F2DF87", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    loadout=Cvar_Get("scr_loadout","0",SETTINGS);
    kit_sort=Cvar_Get("scr_loadout_sort","0",SETTINGS);
    replace_status=Cvar_Get("scr_loadout_replace","1",SETTINGS);
    kit_scale=Cvar_Get("scr_loadout_scale","1",SETTINGS);
    kit_width=Cvar_Get("scr_loadout_width","1",SETTINGS);
    kit_icons=Cvar_Get("scr_loadout_icon_scale","1",SETTINGS);
    kit_text=Cvar_Get("scr_loadout_text_scale","1",SETTINGS);
    kit_icon_alpha=Cvar_Get("scr_loadout_icon_alpha","1",SETTINGS);
    kit_text_alpha=Cvar_Get("scr_loadout_text_alpha","1",SETTINGS);
    kit_font=Cvar_Get("cl_loadout_font_mode","4",SETTINGS);
    CustomFont_Bind(CUSTOM_FONT_LOADOUT,"cl_loadout_font");
    opacity[AH_STATUS]=Cvar_Get("scr_loadout_status_alpha","1",SETTINGS);
    opacity[AH_LOADOUT]=Cvar_Get("scr_loadout_weapons_alpha","1",SETTINGS);
    opacity[AH_SPEED]=Cvar_Get("scr_motion_alpha","1",SETTINGS);
    opacity[AH_VITALS]=Cvar_Get("scr_vitals_alpha","1",SETTINGS);
    opacity[AH_ROUTE]=Cvar_Get("cl_practice_route_alpha","1",SETTINGS);
    kit_theme=Cvar_Get("scr_loadout_colors_inherit","1",SETTINGS);
    kit_custom[AC_TEXT]=Cvar_Get("scr_loadout_color_text","#ffffff",SETTINGS);
    kit_custom[AC_PANEL]=Cvar_Get("scr_loadout_color_panel","#09111a",SETTINGS);
    kit_custom[AC_ACCENT]=Cvar_Get("scr_loadout_color_armor","#5edafa",SETTINGS);
    kit_custom[AC_HEALTH]=Cvar_Get("scr_loadout_color_health","#77ef97",SETTINGS);
    kit_custom[AC_LOSS]=Cvar_Get("scr_loadout_color_low","#ff634d",SETTINGS);
    kit_custom[AC_RESERVE]=Cvar_Get("scr_loadout_color_active","#ffce54",SETTINGS);
    theme_colors=Cvar_Get("scr_arena_colors_inherit","1",SETTINGS);
    custom[AC_TEXT]=Cvar_Get("scr_arena_color_text","#ffffff",SETTINGS);
    custom[AC_PANEL]=Cvar_Get("scr_arena_color_panel","#09111a",SETTINGS);
    custom[AC_ACCENT]=Cvar_Get("scr_arena_color_accent","#69dbee",SETTINGS);
    custom[AC_HEALTH]=Cvar_Get("scr_arena_color_health","#7ceb8e",SETTINGS);
    custom[AC_LOSS]=Cvar_Get("scr_arena_color_loss","#ff8b5c",SETTINGS);
    custom[AC_RESERVE]=Cvar_Get("scr_arena_color_reserve","#ffd770",SETTINGS);
    motion=Cvar_Get("scr_motion_graph", "0", SETTINGS);
    vitals=Cvar_Get("scr_vitals", "0", SETTINGS);
    trail=Cvar_Get("scr_vitals_trail", "0", SETTINGS);
    duration=Cvar_Get("scr_motion_seconds", "3", SETTINGS);
    route=Cvar_Get("cl_practice_route", "0", SETTINGS);
    profile=Cvar_Get("scr_layout_profile", "0", SETTINGS);
    safe=Cvar_Get("scr_layout_16_9", "0", SETTINGS);
    char key[64];
    for (int i=0;i<3;i++) for (int j=0;j<AH_COUNT;j++) {
        Q_snprintf(key,sizeof(key),"scr_layout_%d_pos_%d",i+1,j);
        layout[i][j]=Cvar_Get(key,"-1",SETTINGS);
    }
    for (int i=0;i<(int)q_countof(records);i++) {
        Q_snprintf(key,sizeof(key),"cl_practice_best_%d",i);
        records[i]=Cvar_Get(key,"",SETTINGS);
    }
    Cmd_AddCommand("hud_layout_edit",edit_f);
    Cmd_AddCommand("hud_layout_reset",reset_f);
    Cmd_AddCommand("route_start",point_f);
    Cmd_AddCommand("route_gate",point_f);
    Cmd_AddCommand("route_finish",point_f);
    Cmd_AddCommand("route_clear",clear_route_f);
}
void AH_Shutdown(void)
{
    Z_Free(hits);
    hits=NULL;
    hit_count=hit_capacity=0;
    AH_Clear();
    Cmd_RemoveCommand("hud_layout_edit");
    Cmd_RemoveCommand("hud_layout_reset");
    Cmd_RemoveCommand("route_start");
    Cmd_RemoveCommand("route_gate");
    Cmd_RemoveCommand("route_finish");
    Cmd_RemoveCommand("route_clear");
}
