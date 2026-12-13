// Full-window menu scenery. The renderer batches adjacent quads using the same image.
#include "../client.h"
#include "client/esports.h"
#include "ui.h"

static const struct {
    const char *image, *bed;
    int particles;
    byte light[3];
} scenes[SKY_COUNT] = {
    [SKY_SNOW]      = {"snow", "snow_wind_loop", 78},
    [SKY_RAIN]      = {"rain", "rain_loop", 108},
    [SKY_BLIZZARD]  = {"blizzard", "snow_wind_loop", 150},
    [SKY_HURRICANE] = {"hurricane", "storm_wind_loop", 142},
    [SKY_THUNDER]   = {"thunder", "rain_heavy_loop", 95},
    [SKY_MOON]      = {"moon", "wind_loop", 58},
    [SKY_SEA]       = {"sea", "water_murmur_loop", 0},
    [SKY_FOREST]    = {"forest", "wind_loop", 32},
    [SKY_LAKE]      = {"lake", "water_murmur_loop", 20},
    [SKY_AURORA]    = {"aurora", "wind_loop", 35},
    [SKY_FORGE]     = {"forge", "dust_wind_loop", 68},
    [SKY_REACTOR]   = {"reactor", "blackhole_presence_low", 46},
    [SKY_BOUDOIR]   = {"boudoir", "wind_loop", 0},
    [SKY_ROMANCE]   = {"romance", "water_murmur_loop", 0},
    [SKY_LOVE]      = {"love", "wind_loop", 0},
    [SKY_GANGSTERS] = {"gangsters", "rain_loop", 58},
    [SKY_WAR]       = {"war", "storm_wind_loop", 34},
    [SKY_PLANETS]   = {"planets", "blackhole_presence_low", 0},
    [SKY_CYBERPUNK] = {"cyberpunk", "rain_loop", 74},
    [SKY_VOLCANO]   = {"volcano", "dust_wind_loop", 68},
    [SKY_LUNAR_ORBIT] = {"planets", "blackhole_presence_low"},
    [SKY_EARTH_ORBIT] = {"planets", "wind_loop"},
    [SKY_SUN] = {"planets", "dust_wind_loop"},
    [SKY_BLACK_HOLE] = {"planets", "blackhole_presence_low"},
    [SKY_ICE_WORLD] = {"planets", "snow_wind_loop"},
    [SKY_TIDAL_WORLD] = {"planets", "storm_wind_loop"},
    [SKY_SLAG] = {"slag", "dust_wind_loop", 48, {255, 115, 52}},
    [SKY_GATE] = {"gate", "blackhole_presence_low", 36, {110, 178, 255}},
    [SKY_OUTPOST] = {"outpost", "snow_wind_loop", 64, {255, 92, 75}},
    [SKY_BIO] = {"bio", "blackhole_presence_low", 42, {113, 245, 153}},
    [SKY_POLAR] = {"polar", "wind_loop", 26, {93, 237, 179}},
    [SKY_DUNES] = {"dunes", "dust_wind_loop", 52, {243, 159, 92}},
    [SKY_TWISTER] = {"twister", "storm_wind_loop", 64, {161, 174, 199}},
    [SKY_ERUPTION] = {"eruption", "dust_wind_loop", 76, {255, 119, 51}},
    [SKY_SURF] = {"surf", "water_murmur_loop", 34, {116, 176, 236}},
    [SKY_REEF] = {"reef", "underwater_surface_rain_loop", 30, {93, 214, 255}},
    [SKY_GLACIER] = {"glacier", "snow_wind_loop", 29, {137, 207, 254}},
    [SKY_FALLS] = {"falls", "water_murmur_loop", 52, {160, 223, 213}},
    [SKY_CATS] = {"cats", "rain_loop", 0, {255, 184, 106}},
    [SKY_GEESE] = {"geese", "wind_loop", 0, {243, 186, 131}},
    [SKY_FIREFLIES] = {"fireflies", "wind_loop", 47, {214, 226, 112}},
    [SKY_BUTTERFLIES] = {"butterflies", "wind_loop", 0, {255, 222, 140}},
    [SKY_BOLIDES] = {"bolides", "wind_loop", 44, {167, 196, 255}},
    [SKY_AUTUMN] = {"autumn", "wind_loop", 0, {246, 168, 94}},
    [SKY_INVERSION] = {"inversion", "wind_loop", 19, {170, 166, 230}},
    [SKY_CAVE] = {"cave", "water_murmur_loop", 24, {99, 235, 211}},
    [SKY_YFOREST] = {"yforest", "yule_celesta", 0, {97, 199, 251}},
    [SKY_YTOWN] = {"ytown", "wind_loop", 0, {255, 182, 89}},
    [SKY_YFIR] = {"yfir", "yule_carillon", 0, {251, 196, 73}},
    [SKY_YARENA] = {"yarena", "blackhole_presence_low", 0, {108, 211, 255}},
    [SKY_YTRAIN] = {"ytrain", "dust_wind_loop", 0, {246, 178, 98}},
    [SKY_YWORK] = {"ywork", "yule_celesta", 0, {255, 181, 96}},
    [SKY_YRINK] = {"yrink", "wind_loop", 0, {170, 199, 255}},
    [SKY_YSLEIGH] = {"ysleigh", "snow_wind_loop", 0, {182, 198, 255}},
    [SKY_YGLASS] = {"yglass", "yule_celesta", 0, {243, 202, 143}},
    [SKY_YHARBOR] = {"yharbor", "water_murmur_loop", 0, {134, 197, 245}},
    [SKY_YGINGER] = {"yginger", "wind_loop", 0, {247, 175, 112}},
    [SKY_YBELL] = {"ybell", "yule_carillon", 0, {255, 211, 117}},
    [SKY_YLAMP] = {"ylamp", "snow_wind_loop", 0, {255, 171, 94}},
    [SKY_YICE] = {"yice", "snow_wind_loop", 0, {129, 222, 255}},
    [SKY_YLETTERS] = {"yletters", "wind_loop", 0, {243, 165, 141}},
};

static cvar_t *theme, *background_alpha, *effect_alpha, *game_alpha, *sound, *volume;
static struct {
    menu_weather_t scene, loaded;
    bool high_resolution;
    qhandle_t plate, mask, globe, fx, flow, detail, leaves, wildlife;
    unsigned start, frames, quads;
    uint64_t submit_us;
    bool backdrop, measure, shader;
    unsigned age, total_draws;
} weather;
static struct seed { float x, y, depth, phase; } seeds[150];

static float fraction(float a) { return a - floorf(a); }

static menu_weather_t current_scene(void)
{
    if (!theme || !theme->integer || !(Key_GetDest() & KEY_MENU) || !uis.activeMenu ||
        UI_VisualWorldMode() || CL_EsportsEditing())
        return SKY_OFF;
    return theme->integer > 0 && theme->integer < SKY_COUNT ? theme->integer : SKY_OFF;
}

bool UI_WeatherBackdrop(void) { return weather.backdrop; }

// Keep the two original layer settings unchanged across map transitions.
static float weather_opacity(const cvar_t *layer)
{
    float gain=cls.state==ca_active && cl.frame.valid ? Q_clipf(game_alpha->value,0,1) : 1;
    return gain*Q_clipf(layer->value,0,1);
}

bool UI_WeatherSeeThrough(void)
{
    return current_scene() && weather_opacity(background_alpha)<1;
}

static float cloud_light(unsigned age);

static void weather_info(void)
{
    Com_Printf("MENU_WEATHER scene=%d drawn=%d quads=%u frames=%u avg_submit_us=%.2f shader=%d age=%u bg=%.2f fx=%.2f flash=%.2f\n",
               weather.scene, weather.backdrop, weather.quads, weather.frames,
               weather.frames ? (double)weather.submit_us / weather.frames : 0,
               weather.shader, weather.age, weather_opacity(background_alpha), weather_opacity(effect_alpha),
               weather.scene==SKY_THUNDER ? cloud_light(weather.age) : 0);
    Com_Printf("MENU_WEATHER_WORK draws=%u\n", weather.total_draws);
}

static float seed_fraction(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return (*state >> 8) * (1.f / 16777216.f);
}

static void legacy_opacity(cvar_t *old)
{
    float opacity = 1.f - Q_clipf(old->value*.01f,0,1);
    Cvar_SetValue(background_alpha,opacity,FROM_CODE);
    Cvar_SetValue(effect_alpha,opacity,FROM_CODE);
}

void UI_WeatherInit(void)
{
    const int flags = CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL;
    theme = Cvar_Get("cl_menu_weather", "0", flags);
    bool have_bg = Cvar_FindVar("cl_menu_weather_visibility_bg") != NULL;
    bool have_fx = Cvar_FindVar("cl_menu_weather_visibility_fx") != NULL;
    cvar_t *old = Cvar_Get("cl_menu_weather_transparency","0",CVAR_NOARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    background_alpha = Cvar_Get("cl_menu_weather_visibility_bg","1",flags);
    effect_alpha = Cvar_Get("cl_menu_weather_visibility_fx","1",flags);
    game_alpha = Cvar_Get("cl_menu_weather_visibility_game","1",flags);
    if (old->value) {
        float opacity = 1.f-Q_clipf(old->value*.01f,0,1);
        if (!have_bg) Cvar_SetValue(background_alpha,opacity,FROM_CODE);
        if (!have_fx) Cvar_SetValue(effect_alpha,opacity,FROM_CODE);
    }
    old->changed = legacy_opacity;
    sound = Cvar_Get("cl_menu_weather_sound", "0", flags);
    volume = Cvar_Get("cl_menu_weather_volume", "35", flags);
    memset(&weather, 0, sizeof(weather));
    weather.measure = S_QualificationFixtures();
    if (weather.measure) Cmd_AddCommand("_ui_weather_info", weather_info);
    uint32_t rng = 173;
    for (size_t i = 0; i < q_countof(seeds); i++) {
        seeds[i].x = seed_fraction(&rng);
        seeds[i].y = seed_fraction(&rng);
        seeds[i].depth = seed_fraction(&rng);
        seeds[i].phase = seed_fraction(&rng) * 6.2831853f;
    }
}

// A gradual sheet-lightning pulse followed by distant thunder.
#define STORM_PERIOD 10700u
#define STORM_FLASH 1400u
static float cloud_light(unsigned age)
{
    int msec = (int)(age % STORM_PERIOD) - (int)STORM_FLASH;
    if (msec < 0 || msec > 950) return 0;
    float rise = Q_clipf(msec / 55.f,0,1);
    return rise * expf(-msec / 265.f);
}

void UI_WeatherAudio(void)
{
    static menu_weather_t playing;
    static int last_thunder;
    menu_weather_t scene = current_scene();
    if (!scene) {
        if (playing) S_StopMenuWeather();
        playing = SKY_OFF;
        return;
    }
    float gain = scene && sound->integer ? Q_clipf(volume->value * .01f, 0.f, 1.f) : 0;
    if (!gain) scene = SKY_OFF;
    unsigned age = weather.scene == scene ? cls.realtime - weather.start : 0;
    int thunder = (age + STORM_PERIOD - STORM_FLASH - 1150u) / STORM_PERIOD;
    if (scene != playing) {
        if (playing) S_StopMenuWeather();
        playing = scene;
        last_thunder = thunder;
    }
    if (!scene) return;
    S_MenuWeatherLoop(scenes[scene].bed, gain);
    if (scene == SKY_THUNDER && weather.scene == scene && thunder != last_thunder) {
        S_MenuThunder(S_RegisterSound(thunder & 1 ? "q2prox/avfx/thunder_distant1.wav" :
                                                    "q2prox/avfx/thunder_distant2.wav"), gain);
    }
    last_thunder = thunder;
}

static void scene_plate(menu_weather_t scene, int w, int h, float t, int alpha)
{
    float aspect = scene >= SKY_SLAG ? 5376.f/2250.f : 2.f;
    float uspan = fminf(1, w / (aspect*h)) * .989f;
    float vspan = fminf(1, aspect*h / w) * .989f;
    float u0 = (1-uspan)*.5f, v0 = (1-vspan)*.5f;
    // The moon sits high on the right. Keep it in frame on 4:3 and ultrawide displays.
    if (scene == SKY_MOON) {
        u0 = (1-uspan)*.94f;
        v0 = (1-vspan)*.2f;
    }
    bool water = scene == SKY_LAKE || scene == SKY_SEA || scene == SKY_HURRICANE ||
                 scene == SKY_CYBERPUNK || scene == SKY_ROMANCE || scene == SKY_GANGSTERS;
    bool canopy = scene == SKY_FOREST || scene == SKY_AURORA;
    bool current = scene == SKY_YHARBOR || scene == SKY_SLAG || scene == SKY_SURF || scene == SKY_REEF ||
                   scene == SKY_FALLS || scene == SKY_POLAR || scene == SKY_CAVE;
    int strips = water || canopy || current ? min(h, 80) : 1;
    R_SetColor(MakeColor(232, 232, 232, alpha));
    for (int i = 0; i < strips; i++) {
        int y = h*i/strips, next = h*(i+1)/strips;
        float v = v0 + vspan*(y+next)/(2.f*h);
        float du = 0;
        if (water) {
            float depth = fmaxf(0, v - (scene == SKY_LAKE ? .48f : .55f));
            du = depth * (.006f*sinf(v*44-t*1.6f) + .003f*sinf(v*78+t*1.2f));
        } else if (canopy) {
            float a = scene == SKY_AURORA ? .0042f : .0016f;
            du = a * fmaxf(0, 1-v*1.55f) * sinf(t*.62f+v*10);
        } else if (current) {
            // Bend the moving material while keeping the horizon and rock edges steady.
            float region = v;
            if (scene == SKY_POLAR) region = fmaxf(0, .71f-v);
            if (scene == SKY_SURF || scene == SKY_CAVE || scene == SKY_SLAG || scene == SKY_YHARBOR)
                region = fmaxf(0, v-.49f);
            du = region * (.009f*sinf(v*35-t*2.6f) + .003f*sinf(v*57+t*1.2f));
        }
        R_DrawStretchPicUV(0,y,w,next-y, u0+du,v0+vspan*y/h,
                           u0+du+uspan,v0+vspan*next/h, weather.plate);
    }
    weather.quads = strips;
}

static void sprite(int cell, float x, float y, float w, float h, uint32_t color)
{
    R_SetColor(color);
    float u = (cell % 4) * .25f;
    float v = (cell / 4) * .50f;
    R_DrawStretchPicUV(x-w*.5f,y-h*.5f,w,h,u,v,u+.25f,v+.50f,weather.fx);
    weather.quads++;
}

static void scene_air(menu_weather_t scene, int w, int h, float t, float opacity, unsigned age)
{
    bool snow = scene == SKY_SNOW || scene == SKY_BLIZZARD;
    bool rain = scene == SKY_RAIN || scene == SKY_HURRICANE || scene == SKY_THUNDER ||
                scene == SKY_GANGSTERS || scene == SKY_CYBERPUNK;
    bool stars = scene == SKY_MOON || scene == SKY_AURORA;
    if (stars && weather.shader) return;
    float unit = h / 720.f;
    for (int i = 0; i < scenes[scene].particles; i++) {
        struct seed s = seeds[i];
        float d = .22f + .78f*s.depth, x, y, size, a;
        if (rain || snow) {
            float wind = scene == SKY_BLIZZARD ? .49f : scene == SKY_HURRICANE ? -.68f :
                         rain ? -.14f : .035f;
            x = s.x + wind*t*d*h/w;
            if (snow) x += .018f*sinf(t*(.6f+d)+s.phase)*h/w;
            y = s.y + t*d*(rain ? .92f : scene == SKY_BLIZZARD ? .24f : .12f);
            float px = fraction(x)*(w+32)-16, py = fraction(y)*(h+42)-21;
            size = (snow ? 2+8*d : 7+23*d)*unit;
            a = opacity * (snow ? 80+150*d : 53+74*d);
            int cell = rain ? 1 : size >= 9.f ? 4+i%3 : 0;
            sprite(cell, px,py, rain ? size*.49f : scene==SKY_BLIZZARD ? size*1.8f : size,
                   size, MakeColor(215,229,242,(int)a));
        } else if (scene == SKY_FORGE || scene == SKY_REACTOR || scene == SKY_WAR || scene == SKY_VOLCANO) {
            float life = fraction(s.y+t*(.09f+.13f*d));
            float wind = .034f*sinf(3.8f*life+s.phase)+life*.083f;
            x = fraction(s.x+wind)*w;
            y = (.92f-.88f*life)*h;
            size = (1.9f+4.8f*d)*unit;
            a = opacity*210*sinf(3.14159f*life);
            bool ember = scene != SKY_REACTOR;
            sprite(7,x,y,size,ember ? size*1.9f:size,
                   ember ? MakeColor(255,144+70*d,50,(int)a) : MakeColor(139,252,187,(int)a));
        } else if (stars) {
            a = opacity * (60+130*(.5f+.5f*sinf(t*(.65f+d)+s.phase)));
            size = (1.8f+4.1f*d)*unit;
            sprite(3,s.x*w,s.y*h*.40f,size,size,MakeColor(215,230,252,(int)a));
        } else {
            x = fraction(s.x + t*.009f*d + .014f*sinf(t*.5f+s.phase));
            y = .19f + .77f*fraction(s.y-t*.012f*d+.02f*sinf(t*.62f+s.phase));
            a = opacity*(44+92*(.5f+.5f*sinf(t+s.phase)));
            size = (2.4f+5*d)*unit;
            sprite(2,x*w,y*h,size,size,MakeColor(255,221,151,(int)a));
        }
    }
    if (scene == SKY_HURRICANE || scene == SKY_BLIZZARD) {
        for (int i=0; i<5; i++) {
            float x = fraction(seeds[i].x+t*(.065f+.006f*i));
            sprite(2, x*(w*1.8f)-w*.4f, (.38f+seeds[i].y*.55f)*h,
                   w*.80f, h*.21f, MakeColor(207,224,232,(int)(opacity*55)));
        }
    }
    if (scene == SKY_THUNDER && !weather.shader) {
        int flash = Q_rint(cloud_light(age)*opacity*170);
        if (flash) sprite(2,w*.45f,h*.24f,w*1.35f,h*.86f,MakeColor(218,227,255,flash));
    }
}

static void falling_leaves(int w,int h,float t,float opacity)
{
    if (!weather.leaves) return;
    for (int i=0;i<24;i++) {
        struct seed s=seeds[i];
        float depth=.3f+.7f*s.depth;
        float y=fraction(s.y+t*.073f*depth);
        float x=fraction(s.x+t*.043f*depth+.037f*sinf(t*1.28f+s.phase));
        float size=(6.f+15.f*depth)*h/720.f;
        float turn=t*(1.1f+depth)+s.phase;
        int tile=(int)(fraction(turn*.17f)*8.f);
        float width=size*(.28f+.72f*fabsf(cosf(turn)));
        float fade=Q_clipf(fminf(y,1-y)*16,0,1);
        R_SetColor(MakeColor(255,244,210,Q_rint(215*opacity*fade)));
        R_DrawStretchPicUV(x*w,y*h,width,size,tile*.125f,0,(tile+1)*.125f,1,weather.leaves);
        weather.quads++;
    }
}

static void wildlife_sprite(int row, int frame, float x, float y, float size,
                            bool mirror, int alpha)
{
    float u = frame*.25f, v = row*.25f;
    float left = u + (mirror ? .25f : 0), right = u + (mirror ? 0 : .25f);
    R_SetColor(MakeColor(255,255,255,alpha));
    R_DrawStretchPicUV(x-size*.5f,y-size*.5f,size,size,left,v,right,v+.25f,weather.wildlife);
    weather.quads++;
}

static void moving_wildlife(menu_weather_t scene, int w, int h, float t, float opacity)
{
    if (!weather.wildlife) return;
    if (scene == SKY_CATS) {
        for (int i = 0; i < 3; i++) {
            float path = fraction(t*(.115f+.019f*i) + .31f*i + .15f);
            float size = h*(.193f-.037f*i);
            bool mirror = i == 1;
            float x = (mirror ? 1-path : path)*(w+2*size)-size;
            float y = h*(.87f-.064f*i+.006f*sinf(t*4+i));
            wildlife_sprite(0, (int)(t*13+i)%4, x,y,size,mirror,Q_rint(opacity*250));
        }
    } else if (scene == SKY_GEESE) {
        float route = fraction(.18f+t*.052f);
        for (int i = 0; i < 9; i++) {
            float x = route*(w+1.04f*h)-.50f*h-i*.056f*h;
            float y = h*(.27f+.036f*((i & 1) ? (i+1)/2 : -i/2)+.026f*sinf(t*.7f));
            wildlife_sprite(1, (int)(t*6.8f+i*.73f)%4, x,y,h*.104f,false,Q_rint(opacity*220));
        }
    } else {
        bool fish = scene == SKY_REEF;
        int count = fish ? 14 : 11;
        for (int i = 0; i < count; i++) {
            struct seed s = seeds[i];
            float size = h*((fish ? .046f : .040f) + s.depth*.059f);
            float path = fraction(s.x + t*((fish ? .075f : .022f)+s.depth*.03f));
            float x = i & 1 ? 1-path : path;
            x = x*(w+2*size)-size;
            x += (fish ? .016f : .048f)*h*sinf(t*1.7f+s.phase);
            float y = h*(.30f+s.y*.44f + (fish ? .018f : .046f)*sinf(t*1.4f+s.phase));
            wildlife_sprite(fish ? 3 : 2,(int)(t*(fish ? 8 : 12)+i)%4,
                            x,y,size,i & 1,Q_rint(opacity*(180+75*s.depth)));
        }
    }
}

static void new_scene_effects(menu_weather_t scene, int w, int h, float t, float opacity)
{
    const byte *light = scenes[scene].light;
    float unit = h/720.f;
    for (int i = 0; i < scenes[scene].particles; i++) {
        struct seed s = seeds[i];
        float d = .25f+.75f*s.depth;
        float life = fraction(s.y+t*(.07f+.10f*d));
        float x = s.x, y = s.y, width = (3+7*d)*unit, height = width;
        float a = (80+100*d)*sinf(M_PIf*life);
        int cell = 7;
        switch (scene) {
        case SKY_SLAG: case SKY_ERUPTION:
            x += life*(scene == SKY_ERUPTION ? .15f : .09f)*(s.x-.41f) + .02f*sinf(s.phase+life*4);
            y = scene == SKY_ERUPTION ? .76f-life*.66f : .95f-life*.48f;
            height *= 1.9f;
            break;
        case SKY_GATE: {
            float theta = s.phase+t*(.67f+.4f*d);
            float radius = (.11f+.2f*d)*(1+.09f*sinf(t*2));
            x = .52f + cosf(theta)*radius*h/w;
            y = .48f + sinf(theta)*radius;
            width *= 2.5f; height *= 2.5f;
            break;
        }
        case SKY_OUTPOST:
            x = fraction(s.x-t*(.22f+.14f*d)*h/w);
            y = fraction(s.y+t*.15f*d);
            cell = 0;
            width *= 1.7f;
            break;
        case SKY_BIO:
            x += .033f*sinf(t*.84f+s.phase);
            y = .92f-life*.87f;
            height *= .85f;
            break;
        case SKY_POLAR:
            y *= .55f;
            a *= .62f;
            cell = 3;
            break;
        case SKY_DUNES:
            x = fraction(s.x+t*(.24f+.23f*d)*h/w);
            y = .38f+s.y*.55f+.028f*sinf(t*2+s.phase);
            width *= 5.5f;
            height *= .8f;
            a *= .55f;
            break;
        case SKY_TWISTER: {
            float spin = s.phase+t*(3.3f+2*life);
            x = .52f + (.014f+.19f*life)*cosf(spin)*h/w + .061f*life;
            y = .79f-life*.60f+.010f*sinf(spin);
            width *= 4.7f;
            height *= 2.1f;
            a *= .69f;
            cell = 2;
            break;
        }
        case SKY_SURF:
            x = fraction(s.x+t*.037f);
            y = .66f+.33f*s.y+.038f*sinf(s.x*8-t*2);
            width *= 6.5f;
            height *= 1.5f;
            a *= .65f;
            break;
        case SKY_REEF: case SKY_GLACIER:
            x += .017f*sinf(t*1.3f+s.phase);
            y = .94f-life*.88f;
            cell = scene == SKY_REEF ? 0 : 5;
            a *= .70f;
            break;
        case SKY_FALLS:
            x = .49f+(s.x-.50f)*(.10f+.29f*life);
            y = .15f+.71f*life;
            width *= 1.6f;
            height *= 2.7f;
            cell = 0;
            break;
        case SKY_FIREFLIES:
            x += .039f*sinf(t*.73f+s.phase);
            y = .40f+.56f*s.y+.027f*cosf(t*.95f+s.phase);
            a *= a/150.f;
            width *= 1.8f; height *= 1.8f;
            break;
        case SKY_BOLIDES:
            y *= .63f;
            cell = 3;
            break;
        case SKY_INVERSION:
            x = fraction(s.x+t*.015f*d)*(1.30f)-.15f;
            y = .58f+s.y*.34f;
            width = w*(.18f+.10f*d);
            height = h*(.038f+.07f*d);
            a *= .26f;
            cell = 2;
            break;
        case SKY_CAVE:
            x = fraction(s.x+t*.021f);
            y = .65f+s.y*.31f + .026f*cosf(t*1.6f+s.phase);
            width *= 5.8f;
            a *= .62f;
            break;
        default:
            break;
        }
        sprite(cell,x*w,y*h,width,height,MakeColor(light[0],light[1],light[2],
                                                    Q_rint(opacity*fminf(a,255))));
    }

    if (scene == SKY_REEF || scene == SKY_CATS || scene == SKY_GEESE || scene == SKY_BUTTERFLIES)
        moving_wildlife(scene,w,h,t,opacity);
    if (scene == SKY_AUTUMN)
        falling_leaves(w,h,t*1.45f,opacity);
    if (scene == SKY_BOLIDES) {
        // A broad, fast head followed by a thin chain of fading, closely spaced light.
        for (int i = 0; i < 3; i++) {
            float travel = fmodf(t + .8f + i*3.15f, 8.1f+i*.6f);
            if (travel >= 1.35f) continue;
            for (int j = 0; j < 29; j++) {
                float at = travel-j*.0074f;
                if (at < 0) break;
                float x = .15f + .23f*i + .40f*at*h/w;
                float y = .09f + .063f*i + at*.24f;
                float r = (7.f - j*.15f)*unit;
                int a = Q_rint(opacity*(239-j*8)*fminf(1,(1.35f-travel)*8));
                sprite(7,x*w,y*h,r,r,MakeColor(184+i*31,217,255,a));
            }
        }
    }
    if (scene == SKY_GATE || scene == SKY_OUTPOST || scene == SKY_ERUPTION ||
        scene == SKY_POLAR || scene == SKY_FALLS || scene == SKY_SURF) {
        // Broad spill drawn after the detail to illuminate both scenery and panel.
        float x = .53f+.076f*sinf(t*.61f);
        float y = scene == SKY_POLAR ? .26f : scene == SKY_GATE ? .48f : .74f;
        float glow = (scene == SKY_GATE || scene == SKY_POLAR ? 48 : 26) + 15*sinf(t*1.37f);
        sprite(2,x*w,y*h,h*.86f,h*.43f,MakeColor(light[0],light[1],light[2],Q_rint(glow*opacity)));
    }
}

// Cast a soft gradient onto the panel material before painting the labels.
void UI_WeatherPanelLight(int x,int y,int w,int h)
{
    if (!weather.backdrop || !weather.fx || w<=0 || h<=0) return;
    float alpha=weather_opacity(effect_alpha);
    if (!alpha) return;
    float t=weather.age*.001f, cx=.64f, cy=.18f, level;
    int red,green,blue;
    switch(weather.scene) {
    case SKY_THUNDER:
        cx=.18f+.64f*(.5f+.5f*sinf((weather.age/STORM_PERIOD+21)*2.4f));
        level=cloud_light(weather.age)*156; red=183;green=204;blue=255; break;
    case SKY_MOON:
        cx=.52f+.34f*sinf(t*.075f+.72f);
        cy=.235f-.105f*sinf(t*.083f+.47f);
        level=66; red=139;green=177;blue=239; break;
    case SKY_FOREST:
        cx=.79f+.055f*sinf(t*.88f); level=37+16*sinf(t*1.23f);
        red=255;green=217;blue=139;break;
    case SKY_FORGE: case SKY_REACTOR:
        level=36+15*sinf(t*2.63f); red=weather.scene==SKY_FORGE?254:91;
        green=weather.scene==SKY_FORGE?147:241;blue=weather.scene==SKY_FORGE?73:164;break;
    case SKY_BOUDOIR: case SKY_ROMANCE:
        cx = weather.scene==SKY_BOUDOIR ? .76f : .14f;
        level = 37 + 10*sinf(t*5.2f) + 6*sinf(t*8.9f);
        red=255;green=174;blue=101;break;
    case SKY_LOVE:
        cx=.12f;level=36+10*sinf(t*.73f);red=255;green=181;blue=163;break;
    case SKY_WAR:
        cx=.66f;level=16+98*expf(-5*fmodf(t+1.2f,8.7f));red=255;green=164;blue=96;break;
    case SKY_PLANETS:
        cx=.66f+.037f*sinf(t*.10f);cy=.35f;level=37;red=221;green=193;blue=157;break;
    case SKY_LUNAR_ORBIT: case SKY_EARTH_ORBIT: case SKY_ICE_WORLD: case SKY_TIDAL_WORLD: {
        float phase=.5f-.5f*cosf(t*.215f);
        cx=.50f-.22f*phase;cy=.40f;level=42.f-24.f*phase;
        red=weather.scene==SKY_TIDAL_WORLD?251:weather.scene==SKY_LUNAR_ORBIT?199:125;
        green=weather.scene==SKY_TIDAL_WORLD?127:204;blue=weather.scene==SKY_TIDAL_WORLD?63:234;
        break;
    }
    case SKY_SUN: case SKY_BLACK_HOLE:
        cx=.50f+.044f*sinf(t*.12f);cy=.46f;level=weather.scene==SKY_SUN?54:32;
        red=253;green=193;blue=120;break;
    case SKY_CYBERPUNK:
        cx=.50f+.39f*sinf(t*.71f);level=47+14*sinf(t*3.3f);
        red=Q_rint(66+165*cx);green=Q_rint(218-152*cx);blue=255;break;
    case SKY_VOLCANO:
        cx=.246f;level=47+19*sinf(t*2.8f);red=255;green=135;blue=54;break;
    default:
        if (weather.scene < SKY_SLAG) return;
        red = scenes[weather.scene].light[0];
        green = scenes[weather.scene].light[1];
        blue = scenes[weather.scene].light[2];
        cx = .52f + .20f*sinf(t*.48f);
        cy = .47f + .19f*cosf(t*.31f);
        level = 28 + 16*sinf(t*1.7f);
        break;
    }
    if (level*alpha<1) return;
    R_SetColor(MakeColor(red,green,blue,Q_rint(level*alpha)));
    // Use physical screen coordinates so a detached favorite sees the same light as its neighbours.
    int vx,vy;
    R_GetPresentationRect(&vx,&vy,NULL,NULL);
    float left=(vx+x/uis.scale)/r_config.width, top=(vy+y/uis.scale)/r_config.height;
    float right=left+w/(uis.scale*r_config.width), bottom=top+h/(uis.scale*r_config.height);
    R_DrawStretchPicUV(x,y,w,h,.625f+.11f*(left-cx),.25f+.23f*(top-cy),
                       .625f+.11f*(right-cx),.25f+.23f*(bottom-cy),weather.fx);
    R_ClearColor();
}

void UI_WeatherFreeScenery(void)
{
    if (weather.plate || weather.mask || weather.globe)
        R_FreeMenuWeatherScenery(weather.plate, weather.mask, weather.globe);
    weather.plate = weather.mask = weather.globe = 0;
    weather.loaded = SKY_OFF;
}

void UI_WeatherDraw(unsigned realtime)
{
    menu_weather_t scene = current_scene();
    weather.backdrop = false;
    weather.quads = 0;
    weather.shader = false;
    if (!scene) {
        weather.scene = SKY_OFF;
        weather.age = weather.frames = 0;
        if (weather.loaded && (!theme || !theme->integer)) UI_WeatherFreeScenery();
        return;
    }
    if (!weather_opacity(background_alpha) && !weather_opacity(effect_alpha)) {
        weather.backdrop=true;
        return;
    }
    if (scene != weather.scene) {
        weather.scene = scene;
        weather.start = realtime;
        weather.submit_us = weather.frames = 0;
        weather.detail = scene==SKY_MOON ? R_RegisterImage("/q2pro-x/data/moon/lroc_color_2k.jpg",
                            IT_PIC,IF_PERMANENT|IF_MIPMAP|IF_REPEAT|IF_KEEP_EXTENSION) :
                         scene==SKY_FORGE ? R_RegisterPic("conback") : 0;
        if (scene && !weather.flow) weather.flow=R_RegisterImage("q2prox/menu_weather/flow.png",IT_PIC,IF_PERMANENT|IF_REPEAT);
        if ((scene==SKY_FOREST || scene==SKY_AUTUMN) && !weather.leaves)
            weather.leaves=R_RegisterPic("q2prox/menu_weather/leaves.png");
        if ((scene==SKY_REEF || scene==SKY_CATS || scene==SKY_GEESE || scene==SKY_BUTTERFLIES) && !weather.wildlife)
            weather.wildlife=R_RegisterImage("q2prox/menu_weather/wildlife.png",IT_PIC,
                                             IF_PERMANENT|IF_KEEP_EXTENSION|IF_MIPMAP|IF_OPTIONAL);
        if (scene && !weather.fx) weather.fx = R_RegisterPic("q2prox/menu_weather/fx.png");
    }
    // Keep the selected scenery warm across Esc. Swapping themes or texture tiers
    // releases both large textures, so browsing all twelve costs one landscape.
    bool high_resolution = r_config.width > 2240 || r_config.height > 1120;
    if (scene && (scene != weather.loaded || high_resolution != weather.high_resolution)) {
        UI_WeatherFreeScenery();
        imageflags_t flags = IF_PERMANENT | IF_MENU_SCENERY | IF_MIPMAP | IF_KEEP_EXTENSION;
        const char *name = scenes[scene].image;
        weather.plate = R_RegisterImage(va("q2prox/menu_weather/%s%s.jpg", name,
                                            high_resolution ? "_5k" : ""), IT_PIC, flags | IF_OPTIONAL);
        if (!weather.plate && high_resolution)
            weather.plate = R_RegisterImage(va("q2prox/menu_weather/%s.jpg", name), IT_PIC, flags);
        if (scene < SKY_SLAG)
            weather.mask = R_RegisterImage(va("q2prox/menu_weather/%s_mask.png", name), IT_PIC, flags);
        if (scene == SKY_PLANETS)
            weather.globe = R_RegisterImage("q2prox/menu_weather/giant.jpg", IT_PIC, flags | IF_REPEAT);
        if (scene == SKY_LUNAR_ORBIT || scene == SKY_EARTH_ORBIT)
            weather.globe = R_RegisterMenuOrbitSurface(scene);
        if (scene == SKY_YFOREST || scene == SKY_YTOWN || scene == SKY_YWORK || scene == SKY_YRINK ||
            scene == SKY_YSLEIGH || scene == SKY_YLAMP || scene == SKY_YLETTERS)
            weather.globe = R_RegisterImage(va("q2prox/menu_weather/%s_cast.png", name), IT_PIC, flags);
        weather.high_resolution = high_resolution;
        weather.loaded = scene;
    }
    if (!scene || !weather.plate) return;
    weather.backdrop = true;
    float bg=weather_opacity(background_alpha), fx=weather_opacity(effect_alpha);
    weather.age=realtime-weather.start;
    if (!r_config.width || !r_config.height) return;
    uint64_t begin = weather.measure ? Sys_Microseconds() : 0;
    unsigned age = realtime - weather.start;
    float t = age * .001f;
    bool has_bars = scr_present.width != r_config.width || scr_present.height != r_config.height;
    if (has_bars) R_SetPresentationRect(0,0,0,0);
    R_SetScale(1);
    weather.shader=R_DrawMenuWeather(scene,t,bg,fx,scene==SKY_THUNDER ? cloud_light(age):0,
                                     weather.plate,weather.mask,weather.flow,weather.globe ? weather.globe : weather.detail);
    if (weather.shader) weather.quads++;
    else if (bg) scene_plate(scene,r_config.width,r_config.height,t*fx,Q_rint(bg*255));
    if (weather.fx && fx) {
        if (scene < SKY_SLAG)
            scene_air(scene,r_config.width,r_config.height,t,fx,age);
        else if (scene < SKY_YFOREST)
            new_scene_effects(scene,r_config.width,r_config.height,t,fx);
        else
            weather.quads += UI_DrawHolidayScene(scene,r_config.width,r_config.height,t,fx,
                                                 weather.fx,weather.globe);
    }
    if (scene==SKY_FOREST && fx) falling_leaves(r_config.width,r_config.height,t,fx);
    R_ClearColor();
    if (has_bars) R_SetPresentationRect(scr_present.x,scr_present.y,scr_present.width,scr_present.height);
    if (weather.measure) {
        weather.total_draws++;
        weather.submit_us += Sys_Microseconds()-begin;
        weather.frames++;
    }
}
