/* Verify the actual shared menu/button gain path, without an audio device. */
#include "../src/client/ui/q2prox_music_buttons.c"
#include <assert.h>

static cvar_t preference={.integer=1,.value=1};
static bool intro;
static int online;
static unsigned clock_ms=500;
unsigned Sys_Milliseconds(void) { return clock_ms; }
bool CL_StartupIntro_IsActive(void) { return intro; }
int OnlineMusic_StreamState(void) { return online; }
bool OGG_StartupIntroUserDismiss(void) { intro=false;return true; }
cvar_t *Cvar_Get(const char *name,const char *value,int flags)
{
    assert(!strcmp(name,"cl_q2prox_startup_intro_music") && !strcmp(value,"1"));
    assert((flags & (CVAR_ARCHIVE|CVAR_Q2PROXCFG_GLOBAL))==(CVAR_ARCHIVE|CVAR_Q2PROXCFG_GLOBAL));
    return &preference;
}
void Cvar_SetByVar(cvar_t *v,const char *value,from_t from)
{
    assert(v==&preference);v->integer=atoi(value);v->value=v->integer;
    if(v->changed)v->changed(v);
}
static void advance(unsigned d) { clock_ms+=d;Q2PX_MusicButtons_Tick(); }
int main(void)
{
    Q2PX_MusicButtons_Reset();intro=true;advance(1);
    assert(Q2PX_MusicButtons_MuteGain()==1);
    Cvar_SetByVar(&preference,"0",FROM_MENU);advance(1);
    assert(Q2PX_MusicButtons_MuteGain()==1);advance(100);
    assert(Q2PX_MusicButtons_MuteGain()==.5f);advance(100);
    assert(Q2PX_MusicButtons_MuteGain()==0 && intro);
    /* Cold startup or sound restart with saved OFF is silent before AND after Tick. */
    Q2PX_MusicButtons_Reset();assert(Q2PX_MusicButtons_MuteGain()==0);
    advance(1);assert(Q2PX_MusicButtons_MuteGain()==0);
    s_slot[MB_INTRO_SOUND]=(mb_slot_t){.visible=true,.cx=20,.cy=20,.r=11};
    assert(Q2PX_MusicButtons_Click(20,20) && preference.integer==1 && !s_intro_muted);
    advance(1);assert(Q2PX_MusicButtons_MuteGain()==0);advance(200);
    assert(Q2PX_MusicButtons_MuteGain()==1);
    assert(Q2PX_MusicButtons_Click(20,20) && preference.integer==0 && s_intro_muted);
    advance(1);advance(200);assert(Q2PX_MusicButtons_MuteGain()==0);
    intro=false;online=2;advance(1);advance(200);
    assert(Q2PX_MusicButtons_MuteGain()==1 && !s_online_muted);
    s_online_muted=true;advance(1);advance(200);
    Cvar_SetByVar(&preference,"1",FROM_MENU);advance(200);
    assert(s_online_muted && Q2PX_MusicButtons_MuteGain()==0);
    puts("Intro music: global default ON, saved OFF cold-start silence, shared button/menu preference, live ramps, visual clock and online mute independence: PASS");
}
