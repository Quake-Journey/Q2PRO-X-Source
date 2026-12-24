/* Session-only competitive rendering and local input-to-present telemetry. */
#include "client.h"
#include "arena_hud.h"
#include "client/ui.h"
#include "client/esports.h"
#include "common/q2prox_modcfg_catalog.h"
#include "custom_font.h"
#include "interface_font.h"
#include "menu_colors.h"
#include "refresh/refresh.h"
#include "system/system.h"

#define HISTORY 48
typedef struct {
    cvar_t *mode, *meter, *interval, *inherit, *render_color, *input_color;
    cvar_t *pos_x, *pos_y, *opacity;
    cvar_t *panel_color, *font_inherit, *font_mode;
    custom_font_role_t role;
} esports_profile_t;
static esports_profile_t profiles[Q2PX_MODCFG_TARGET_COUNT];
static esports_profile_t *active;
enum { PANEL_WIDTH = 160, PANEL_HEIGHT = 83, MARGIN = 4 };
static struct {
    esports_profile_t *profile;
    vrect_t rect;
    int mx, my, grab_x, grab_y;
    bool dragging;
} editor;

bool CL_EsportsEditing(void) { return editor.profile != NULL || AH_Editing(); }
void CL_EsportsEditorClose(void) { AH_EditClose(); memset(&editor, 0, sizeof(editor)); }
static esports_profile_t *cmd_profile(void)
{
    q2px_modcfg_target_t target;
    return Cmd_Argc() == 2 && Q2PROX_ModCfgTargetFromGameDir(Cmd_Argv(1), &target)
        ? &profiles[target] : NULL;
}
static void edit_f(void)
{
    CL_EsportsEditorClose();
    if (Key_GetDest() & KEY_MENU) editor.profile = cmd_profile();
}
static void reset_position_f(void)
{
    esports_profile_t *p = cmd_profile();
    if (p) {
        Cvar_SetValue(p->pos_x, 100, FROM_MENU);
        Cvar_SetValue(p->pos_y, 100, FROM_MENU);
    }
}
static int travel(int size, int panel) { return max(0, size - panel - 2 * MARGIN); }
void CL_EsportsEditorMouse(int content_x, int content_y)
{
    if (AH_Editing()) { AH_EditMouse(content_x,content_y); return; }
    float scale = SCR_GetHudScale();
    if (scale <= 0) scale = 1;
    editor.mx = Q_rint(content_x * scale);
    editor.my = Q_rint(content_y * scale);
    if (!editor.dragging || !editor.profile) return;
    int w = travel(Q_rint(scr_present.width * scale), PANEL_WIDTH);
    int h = travel(Q_rint(scr_present.height * scale), PANEL_HEIGHT);
    if (w) Cvar_SetValue(editor.profile->pos_x, 100.f * Q_clip(editor.mx - editor.grab_x - MARGIN, 0, w) / w, FROM_MENU);
    if (h) Cvar_SetValue(editor.profile->pos_y, 100.f * Q_clip(editor.my - editor.grab_y - MARGIN, 0, h) / h, FROM_MENU);
}
void CL_EsportsEditorKey(int key, bool down, bool inside)
{
    if (AH_Editing()) { AH_EditKey(key,down,inside); return; }
    if (down && (key == K_ENTER || key == K_KP_ENTER || key == K_ESCAPE || key == K_MOUSE2)) {
        CL_EsportsEditorClose();
    } else if (key == K_MOUSE1) {
        const vrect_t r = editor.rect;
        editor.dragging = down && inside && editor.mx >= r.x && editor.mx < r.x + r.width &&
                          editor.my >= r.y && editor.my < r.y + r.height;
        if (editor.dragging) {
            editor.grab_x = editor.mx - r.x;
            editor.grab_y = editor.my - r.y;
        }
    }
}
esports_mode_t cl_esports_mode;
typedef struct { float render, input, gpu; } latency_point_t;
static struct {
    uint64_t begin, pending_input, frame_input, window, render_sum, input_sum;
    double gpu_sum;
    unsigned renders, inputs, gpus, next, count;
    latency_point_t history[HISTORY];
} meter;
static unsigned generation = 1;
static void reset_meter(void)
{
    memset(&meter, 0, sizeof(meter));
    if (!++generation) generation = 1;
}
/* The selected profile belongs to this connection, not the last mod edited. */
const char *CL_EsportsActiveModeName(void)
{
    return active ? active->mode->name : NULL;
}

static void profile_changed(cvar_t *unused)
{
    const int mode = active ? active->mode->integer : 0;
    esports_mode_t selected = mode == ESPORTS_MAXIMUM ? ESPORTS_MAXIMUM :
                             mode == ESPORTS_BALANCED ? ESPORTS_BALANCED : ESPORTS_OFF;
    if (selected != cl_esports_mode) {
        cl_esports_mode = selected;
        reset_meter();
    }
}
static void meter_changed(cvar_t *var)
{
    if (active && (var == active->meter || var == active->interval))
        reset_meter();
}
static cvar_t *setting(const char *prefix, const char *suffix, const char *value)
{
    char name[80];
    Q_snprintf(name, sizeof(name), "%s_%s", prefix, suffix);
    return Cvar_Get(name, value, CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
}
static bool measuring(void)
{
    return active && active->meter->integer && cls.state == ca_active;
}
unsigned CL_EsportsMeterEpoch(void)
{
    return measuring() ? generation : 0;
}
void CL_EsportsGpu(float milliseconds)
{
    if (milliseconds >= 0 && measuring()) {
        meter.gpu_sum += milliseconds;
        meter.gpus++;
    }
}
static void status_f(void)
{
    int i = active ? (int)(active - profiles) : -1;
    Com_Printf("Esports: mod=%s mode=%d meter=%d samples=%u\n",
               active ? Q2PROX_ModCfgTargetName(i) : "-", cl_esports_mode,
               active && active->meter->integer, meter.count);
    R_EsportsStatus();
    unsigned trails = 0;
    for (int j = 0; cls.state == ca_active && j < cl.refdef.num_particles; j++)
        trails += cl.refdef.particles[j].q2px_projectile_reflect;
    Com_Printf("Esports combat: particles=%d trails=%u\n",
               cls.state == ca_active ? cl.refdef.num_particles : 0, trails);
    if (meter.count) {
        latency_point_t p = meter.history[(meter.next + HISTORY - 1) % HISTORY];
        Com_Printf("Esports sample: render_ms=%.3f input_ms=%.3f gpu_ms=%.3f\n", p.render, p.input, p.gpu);
    }
}
void CL_EsportsInit(void)
{
    for (int i = 0; i < Q2PX_MODCFG_TARGET_COUNT; i++) {
        esports_profile_t *p = &profiles[i];
        char prefix[64], font[72];
        Q_snprintf(prefix, sizeof(prefix), "cl_esports_%s", Q2PROX_ModCfgTargetName(i));
        for (char *s = prefix; *s; ++s)
            if (*s == '-') *s = '_';
        p->mode = setting(prefix, "mode", "0");
        p->meter = setting(prefix, "meter", "0");
        p->interval = setting(prefix, "interval", "1");
        p->pos_x = setting(prefix, "x", "100");
        p->pos_y = setting(prefix, "y", "100");
        p->opacity = setting(prefix, "opacity", "0.85");
        p->inherit = setting(prefix, "colors_inherit", "1");
        p->render_color = setting(prefix, "color_render", "#64ccff");
        p->input_color = setting(prefix, "color_input", "#ffd570");
        p->panel_color = setting(prefix, "color_panel", "#141820");
        p->font_inherit = setting(prefix, "font_inherit", "1");
        p->font_mode = setting(prefix, "font_mode", "1");
        p->role = (custom_font_role_t)(CUSTOM_FONT_ESPORTS_BASE + i);
        Q_snprintf(font, sizeof(font), "%s_font", prefix);
        CustomFont_Bind(p->role, font);
        p->mode->changed = profile_changed;
        p->meter->changed = meter_changed;
        p->interval->changed = meter_changed;
    }
    Cmd_AddCommand("esports_hud_edit", edit_f);
    Cmd_AddCommand("esports_hud_reset", reset_position_f);
    Cmd_AddCommand("cl_esports_status", status_f);
}
void CL_EsportsDisconnect(void)
{
    active = NULL;
    cl_esports_mode = ESPORTS_OFF;
    reset_meter();
}
void CL_EsportsServer(const char *gamedir)
{
    q2px_modcfg_target_t target;
    active = NULL;
    if (!cls.demo.playback && cls.netchan.protocol &&
        (!NET_IsLocalAddress(&cls.netchan.remote_address) ||
         (sv_running->integer == ss_game &&
          (Cvar_VariableInteger("deathmatch") || Cvar_VariableInteger("coop")))) &&
        Q2PROX_ModCfgTargetFromGameDir(gamedir, &target))
        active = &profiles[target];
    profile_changed(NULL);
    reset_meter();
}
void CL_EsportsInput(void)
{
    /* Keep the oldest game input consumed since the previous rendered frame.
     * No input produces a gap, even if the renderer is busy. */
    if (cls.key_dest == KEY_GAME && measuring() && !meter.pending_input)
        meter.pending_input = Sys_Microseconds();
}
void CL_EsportsBeginFrame(void)
{
    if (!measuring()) {
        if (meter.begin || meter.window || meter.pending_input)
            reset_meter();
        return;
    }
    meter.begin = Sys_Microseconds();
    if (!meter.window) meter.window = meter.begin;
    if (!meter.frame_input) meter.frame_input = meter.pending_input;
    meter.pending_input = 0;
}
void CL_EsportsPresent(bool success, uint64_t finished)
{
    if (!meter.begin) return;
    uint64_t start = meter.begin;
    meter.begin = 0;
    if (!success || finished < start) return;
    meter.render_sum += finished - start;
    meter.renders++;
    if (meter.frame_input && meter.frame_input <= finished) {
        meter.input_sum += finished - meter.frame_input;
        meter.inputs++;
    }
    meter.frame_input = 0;
    float interval = Q_clipf(active->interval->value, 0.1f, 5.0f);
    if (finished - meter.window < (uint64_t)(interval * 1000000.0f)) return;
    latency_point_t *p = &meter.history[meter.next];
    p->render = meter.render_sum / (1000.0 * meter.renders);
    p->input = meter.inputs ? meter.input_sum / (1000.0 * meter.inputs) : -1;
    p->gpu = meter.gpus ? meter.gpu_sum / meter.gpus : -1;
    meter.gpu_sum = 0;
    meter.gpus = 0;
    meter.next = (meter.next + 1) % HISTORY;
    if (meter.count < HISTORY) meter.count++;
    meter.window = finished;
    meter.renders = meter.inputs = 0;
    meter.render_sum = meter.input_sum = 0;
}
static uint32_t color(const esports_profile_t *profile, cvar_t *var, menu_color_role_t role, uint32_t fallback)
{
    color_t c;
    uint32_t rgba = MenuColors_Get(role, fallback);
    if (!profile->inherit->integer && SCR_ParseColor(var->string, &c))
        rgba = (c.u32 & 0xffffffu) | (fallback & 0xff000000u);
    unsigned alpha = Q_rint((rgba >> 24) * Q_clipf(profile->opacity->value, 0, 1));
    return (rgba & 0xffffffu) | (alpha << 24);
}
static void label(const esports_profile_t *profile, int x, int y, const char *s, qhandle_t font)
{
    if (profile->font_inherit->integer) {
        IFaceFont_DrawHudStringSized(x, y, 0, strlen(s), s, 8, 11, font);
        return;
    }
    for (; *s; s++, x += 8) {
        if (!profile->font_mode->integer) R_DrawChar(x, y, 0, *s, font);
        else IFaceFont_DrawRoleByte(profile->role, x, y, *s, 8, 11, font);
    }
}
static void draw_panel(esports_profile_t *profile, int width, int height, qhandle_t font, bool preview)
{
    if (width < PANEL_WIDTH || height < PANEL_HEIGHT) return;
    int x = min(MARGIN, width - PANEL_WIDTH) + Q_rint(travel(width, PANEL_WIDTH) * Q_clipf(profile->pos_x->value, 0, 100) / 100);
    int y = min(MARGIN, height - PANEL_HEIGHT) + Q_rint(travel(height, PANEL_HEIGHT) * Q_clipf(profile->pos_y->value, 0, 100) / 100);
    if (!preview) {
        AH_Position(AH_LATENCY,width,height,PANEL_WIDTH,PANEL_HEIGHT,&x,&y);
        static const arena_widget_t target[Q2PX_MODCFG_TARGET_COUNT]={
            [Q2PX_MODCFG_TARGET_BASEQ2]=AH_LATENCY, [Q2PX_MODCFG_TARGET_OPENFFA]=AH_LATENCY_FFA,
            [Q2PX_MODCFG_TARGET_OPENTDM]=AH_LATENCY_TDM, [Q2PX_MODCFG_TARGET_OPENTDM_X]=AH_LATENCY_TDM_X
        };
        if (profile->opacity->value>0)
            AH_PickBox(target[profile-profiles],(vrect_t){x,y,PANEL_WIDTH,PANEL_HEIGHT},width,height);
    }
    if (preview) {
        editor.rect = (vrect_t){ x, y, PANEL_WIDTH, PANEL_HEIGHT };
        R_DrawFill32(x-1, y-1, PANEL_WIDTH+2, 1, U32_WHITE);
        R_DrawFill32(x-1, y+PANEL_HEIGHT, PANEL_WIDTH+2, 1, U32_WHITE);
        R_DrawFill32(x-1, y, 1, PANEL_HEIGHT, U32_WHITE);
        R_DrawFill32(x+PANEL_WIDTH, y, 1, PANEL_HEIGHT, U32_WHITE);
    }
    const uint32_t saved = R_GetColor();
    uint32_t colors[] = {
        color(profile, profile->render_color, MENU_COLOR_ACCENT, MakeColor(100,204,255,255)),
        color(profile, profile->input_color, MENU_COLOR_SECTION_TEXT, MakeColor(255,213,112,255)),
        color(profile, profile->render_color, MENU_COLOR_TEXT, MakeColor(200,200,200,255))
    };
    R_DrawFill32(x, y, 160, 83, color(profile, profile->panel_color, MENU_COLOR_PANEL, MakeColor(20,24,32,210)));
    unsigned count = profile == active && measuring() ? meter.count : 0;
    latency_point_t latest = count ? meter.history[(meter.next+HISTORY-1)%HISTORY] :
                                         (latency_point_t){ -1, -1, -1 };
    float range = 16.67f;
    for (unsigned i=0; i<count; i++)
        range = max(range, max(meter.history[i].gpu, max(meter.history[i].render, meter.history[i].input)));
    for (int row=0; row<3; row++) {
        char line[40];
        float v = row == 2 ? latest.gpu : row == 1 ? latest.input : latest.render;
        const char *name = row == 2 ? "GPU" : row == 1 ? "Input" : "Render";
        if (v < 0) Q_snprintf(line,sizeof(line),"%s   -- ms",name);
        else Q_snprintf(line,sizeof(line),"%s   %.2f ms",name,v);
        int top = y + 2 + row * 27;
        R_SetColor(colors[row]);
        label(profile, x+5, top, line, font);
        R_DrawFill32(x+6,top+24,144,1,(colors[row] & 0xffffffu) | ((colors[row] >> 26) << 24));
        for (unsigned i=0; i<count; i++) {
            latency_point_t p = meter.history[(meter.next+HISTORY-meter.count+i)%HISTORY];
            float sample = row == 2 ? p.gpu : row == 1 ? p.input : p.render;
            if (sample < 0) continue;
            int h = 1 + (int)(10 * sample / range);
            R_DrawFill32(x+6+3*(HISTORY-meter.count+i),top+24-h,2,h,colors[row]);
        }
    }
    R_SetColor(saved);
}


static void draw_in_hud_space(esports_profile_t *profile, qhandle_t font, bool editing)
{
    float scale = SCR_GetHudScale();
    if (scale <= 0) scale = 1;
    R_SetScale(scale);
    draw_panel(profile, Q_rint(scr_present.width * scale), Q_rint(scr_present.height * scale), font, editing);
    R_SetScale(1.f);
}
void CL_EsportsDraw(qhandle_t font)
{
    if (editor.profile) return;  /* The position editor draws this panel itself. */
    esports_profile_t *profile = active;
    const char *page = (cls.key_dest & KEY_MENU) ? UI_GetActiveMenuName() : NULL;
    if (!profile && page && !strncmp(page, "q2prox_esports_", 15)) {
        static const char *const names[Q2PX_MODCFG_TARGET_COUNT] = {
            "baseq2", "opentdm", "openffa", "opentdm_x"
        };
        for (int i = 0; i < Q2PX_MODCFG_TARGET_COUNT; ++i)
            if (!strcmp(page + 15, names[i])) profile = &profiles[i];
    }
    if (profile && profile->meter->integer && (page || measuring()))
        draw_in_hud_space(profile, font, false);
}

void CL_EsportsEditorDraw(qhandle_t font)
{
    if (AH_Editing()) { AH_EditDraw(font); return; }
    draw_in_hud_space(editor.profile, font, true);
}
