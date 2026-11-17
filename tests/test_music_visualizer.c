/* Exercise production PCM capture, queue-time alignment and FFT without a
 * device/window. No fabricated animation or test command enters the client. */
#include "../src/client/music_visualizer.c"
#include <assert.h>

static bool custom_palette;
static menu_color_role_t seen_role;
uint32_t MenuColors_Get(menu_color_role_t role, uint32_t original) {
    seen_role=role;
    return custom_palette ? ((original & 0xff000000u) | 0x000033ffu) : original;
}
static cvar_t cv={.integer=1}, volume={.value=1}, transparency_cv={.value=.10f};
cvar_t *s_volume=&volume;
bool s_active=true;
static int delay, state=2, draws;
static int min_x, max_x, min_y, max_y, max_alpha;
static float mute=1;
static int queue_delay(void) { return delay; }
static const sndapi_t api={.raw_playback_delay=queue_delay};
const sndapi_t *s_api=&api;
cvar_t *Cvar_Get(const char *name,const char *value,int flags)
{
    if (!strcmp(name,"cl_music_online_menu_transparency")) {
        assert(!strcmp(value,"0.10") && (flags & CVAR_Q2PROXCFG_GLOBAL));
        return &transparency_cv;
    }
    return &cv;
}
static unsigned clock_ms=100;
unsigned Sys_Milliseconds(void) { return clock_ms; }
void Cvar_SetByVar(cvar_t *v,const char *s,from_t from)
{ v->value=strtof(s,NULL);v->integer=(int)v->value;if(v->changed)v->changed(v); }
static void frame(unsigned delta)
{ clock_ms+=delta;draws=max_alpha=0;MusicViz_Draw(1280,720); }
void *Z_Mallocz(size_t n) { return calloc(1,n); }
void Z_Free(void *p) { free(p); }
int OnlineMusic_StreamState(void) { return state; }
float OnlineMusic_EffectiveVolume(void) { return 1; }
float Q2PX_MusicButtons_MuteGain(void) { return mute; }
void R_DrawFill32(int x,int y,int w,int h,uint32_t c)
{
    assert(w>0 && h>0);draws++;
    min_x=min(min_x,x);max_x=max(max_x,x+w);min_y=min(min_y,y);max_y=max(max_y,y+h);
    color_t col={.u32=c};max_alpha=max(max_alpha,col.u8[3]);
}
int main(void)
{
    MusicViz_Init();
    transparency_cv.value=1;
    for(int style=1;style<=4;style++) {
        uint32_t original=MakeColor(25,120,220,200);
        custom_palette=false;
        assert(faded(original,.5f,style)==MakeColor(25,120,220,100));
        custom_palette=true;
        assert(faded(original,.5f,style)==(style==4 ? MakeColor(25,120,220,100) : MakeColor(255,51,0,100)));
        if(style<4) assert(seen_role==MENU_COLOR_MUSIC_SPECTRUM+style-1);
    }
    custom_palette=false; transparency_cv.value=.1f;
    float pcm[8192];
    for(int i=0;i<4096;i++) pcm[2*i]=pcm[2*i+1]=.5f*sinf(2*M_PI*1000*i/48000);
    cv.integer=0;MusicViz_Submit(4096,48000,4,2,pcm,1);assert(!mv);
    cv.integer=1;MusicViz_Submit(4096,48000,4,2,pcm,1);assert(mv && mv->written==4096);
    delay=3000;assert(!analyze());assert(mv->analyzed==0); // only 1096 frames heard
    delay=1024;assert(analyze() && mv->analyzed==3072);
    int peak=0;for(int b=1;b<MV_BANDS;b++)if(mv->bands[b]>mv->bands[peak])peak=b;
    float hz=35*powf(18000.f/35,(float)peak/MV_BANDS);assert(hz>800 && hz<1200);
    MusicViz_Draw(1280,720);assert(!draws && presentation->live_gain==0);
    frame(500);assert(draws>0 && presentation->live_gain>0 && presentation->live_gain<.2f);
    frame(500);assert(presentation->live_gain==.5f);
    frame(1000);assert(presentation->live_gain==1);
    state=3;assert(!analyze());state=2;mute=0;assert(!analyze());mute=1;
    s_active=false;assert(!analyze());s_active=true;volume.value=0;assert(!analyze());volume.value=1;
    MusicViz_Reset();assert(!mv->written && !mv->analyzed && !mv->bands[peak]);
    memset(pcm,0,sizeof(pcm));MusicViz_Submit(4096,48000,4,2,pcm,1);delay=0;assert(analyze());
    for(int b=0;b<MV_BANDS;b++)assert(mv->bands[b]==0); // silence cannot invent a spectrum
    for(int style=1;style<=5;style++) { cv.integer=style;MusicViz_Draw(1280,720); }
    /* Widescreen and portrait: same music must use both dimensions. */
    for(int b=0;b<MV_BANDS;b++)mv->bands[b]=.8f;
    cv.integer=3;
    const int sizes[][2]={{5160,2160},{1280,900},{900,1600}};
    for(unsigned i=0;i<q_countof(sizes);i++) {
        min_x=min_y=INT_MAX;max_x=max_y=0;
        MusicViz_Draw(sizes[i][0],sizes[i][1]);
        assert(max_x-min_x>sizes[i][0]*.8f && max_y-min_y>sizes[i][1]*.8f);
        assert(min_x>=0 && min_y>=0 && max_x<=sizes[i][0] && max_y<=sizes[i][1]);
    }
    for(int style=1;style<=5;style++) {
        cv.integer=style;
        /* Include nonzero spectrogram history, not just the live spectrum. */
        for(int r=0;r<MV_HISTORY;r++)for(int b=0;b<MV_BANDS;b++)mv->history[r][b]=.8f;
        transparency_cv.value=1;max_alpha=0;MusicViz_Draw(1280,720);int full=max_alpha;
        transparency_cv.value=.5f;max_alpha=0;MusicViz_Draw(1280,720);
        assert(full>0 && abs(max_alpha*2-full)<=1);
        transparency_cv.value=0;draws=0;MusicViz_Draw(1280,720);assert(!draws);
    }
    transparency_cv.value=1;
    cv.integer=3;frame(1);int last_draws=draws,last_alpha=max_alpha;
    /* An audio stop/reset cannot erase the last rendered image. */
    MusicViz_Reset();state=4;frame(1);
    assert(presentation->falling && !presentation->live && draws==last_draws && max_alpha==last_alpha);
    assert(presentation->ending_style==3);
    uint32_t stored=presentation->ending[0].color;
    custom_palette=true;frame(1);assert(seen_role==MENU_COLOR_MUSIC_RADIAL);
    assert(presentation->ending[0].color==stored);
    custom_palette=false;frame(1);assert(presentation->ending[0].color==stored);
    frame(450);assert(draws>0 && max_alpha<last_alpha && presentation->falling);
    frame(450);assert(draws>0 && draws<=MV_FLAKES); // only flakes remain
    mv_flake_t f=presentation->flakes[0];
    assert(f.y+f.speed*1.2f+.055f*1.2f*1.2f > f.y+f.speed*.9f+.055f*.9f*.9f);
    frame(800);assert(draws>0 && max_alpha<last_alpha/2);
    frame(800);frame(700);assert(!draws && !presentation->falling);
    /* Resuming starts a new fade without discarding an already falling tail. */
    state=2;MusicViz_Submit(4096,48000,4,2,pcm,1);cv.integer=2;
    frame(1);assert(!draws);frame(500);frame(500);frame(1000);assert(draws>0);
    state=3;frame(1);frame(300);assert(presentation->falling);
    state=2;frame(1);assert(presentation->falling && presentation->live_gain==0 && draws>0);
    frame(500);assert(presentation->live_gain>0 && presentation->falling);
    frame(1001);assert(!presentation->falling && presentation->live_gain==0); // reopen menu
    frame(500);frame(500);frame(1000);
    cv.integer=0;frame(1);assert(presentation->falling && mv);
    MusicViz_Submit(4096,48000,4,2,pcm,1);assert(!mv && presentation->falling);
    frame(800);frame(800);frame(800);frame(800);assert(!mv && !presentation);
    Cvar_SetByVar(&transparency_cv,"50",FROM_CODE);assert(fabsf(transparency_cv.value-.10f)<.0001f);
    Cvar_SetByVar(&transparency_cv,"-1",FROM_CODE);assert(!transparency_cv.value);
    puts("Music visualizer: PCM/queue FFT, alpha 0/.5/1 and old-percent migration, radial coverage, real-time fade-in, falling dissolve after reset, pause/resume, disable/free: PASS");
}
