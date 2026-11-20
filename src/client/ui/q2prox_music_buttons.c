/*
===========================================================================
Q2PRO-X 1.5 — the music buttons beside the main-menu wordmark.

Round, glowing controls to the right of the Q2PRO-X logo:

  * while the startup Intro is presenting — a note that mutes it, and a power
    symbol that ends it;
  * while online music is playing — the same note, muting that instead.

They are drawn in the logo's own visual language: a soft blue/cyan/white glow
that breathes, a rim that catches it, and a shadow underneath whose length
follows the pulse, exactly as the wordmark's own light does to the panel.

Muted is a state, not an absence: the note keeps its blue, gains a slash, and
stops breathing.  Nothing about the button disappears, so the way back is
always visible.

Everything here is procedural — discs and spans through R_DrawFill32 — because
a new .png would be one more file to lose out of a package, and this feature is
supposed to survive that.  All shapes are anti-aliased on their horizontal
edges, which at this size is what the eye reads as round.

The mute is a gain, never a volume cvar: "это не должно влиять на сами
параметры громкости конечно никак" applies here exactly as it does to the
map-load fade, and for the same reason.  It ramps over a fifth of a second so
the click does not pop.
===========================================================================
*/

#include "../menu_colors.h"
#include "ui.h"
#include "system/system.h"
#include "client/sound/sound.h"
#include "../online_music.h"

/* ---- geometry -------------------------------------------------------- */

/* Sized against the wordmark, not against a guess: the PO's first look was
 * "слишком большая, нужно её поменьше раза в полтора", so this is the earlier
 * 17 px radius over 1.5. */
#define MB_RADIUS           11      /* logical pixels                     */
#define MB_GAP              10      /* between buttons                    */
#define MB_LOGO_GAP         26      /* between the wordmark and the first  */
#define MB_MUTE_RAMP_MS     200u    /* long enough not to click            */
/* How solid the glass reads.  He asked for the button to be translucent, so
 * the interior is a tint over whatever is behind it rather than a lid. */
#define MB_GLASS            0.42f
#define MB_INK              0.94f   /* the glyph, still clearly readable   */

typedef enum {
    MB_INTRO_SOUND,
    MB_INTRO_STOP,
    MB_ONLINE_SOUND,
    MB_COUNT
} mb_id_t;

typedef struct {
    bool  visible;
    int   cx, cy, r;
} mb_slot_t;

static mb_slot_t s_slot[MB_COUNT];
static bool      s_intro_muted;
static cvar_t   *s_intro_music;
static bool      s_intro_seen;
static bool      s_online_muted;
static bool      s_mute_state;          /* what the ramp is heading towards */
static unsigned  s_mute_change_ms;
static int       s_hot = -1;            /* the button under the cursor      */
static unsigned  s_press_ms[MB_COUNT];  /* for the click flash              */

/* Observed work, not settings: what the draw path actually did.  A row that
 * only repeated a cvar back would prove nothing about whether anything was
 * ever put on the screen. */
static unsigned  s_draw_calls;
static unsigned  s_last_draw_ms;
static int       s_last_visible;
static unsigned  s_clicks[MB_COUNT];

/* ---- what is playing ------------------------------------------------- */

/* The PURE query, deliberately.
 *
 * This runs inside S_Q2PX_MapLoadFadeApply(), which the sound update and the
 * screen update both call - several times a frame during a load.  The obvious
 * alternative, CL_StartupIntro_GetPresentation(), is NOT a query: it advances
 * the Intro's visual clock, can consume the Intro on its wall-clock deadline,
 * and from there reaches CL_UpdateFrameTimes(), which reconfigures the frame
 * scheduler.  Driving the frame scheduler from inside the audio path is how the
 * client froze on quit.  Ask the question that only answers it. */
static bool mb_intro_present(void)
{
    return CL_StartupIntro_IsActive();
}

static void mb_intro_music_changed(cvar_t *var)
{
    /* Use the existing gain ramp. Never alter s_volume or online volume. */
    s_intro_muted = !var->integer;
}

/* The online player owns the stream: loading, playing or paused all mean the
 * button has something to act on.  Stopped / ended / error mean it has not, and
 * then it is not drawn at all - which is also the answer to "если онлайн музыка
 * вообще выключена была при старте игры то иконку не отображать". */
static bool mb_online_present(void)
{
    int st = OnlineMusic_StreamState();
    return st == 1 || st == 2 || st == 3;
}

/* ---- the mute gain --------------------------------------------------- */

static bool mb_effective_mute(void)
{
    if (mb_intro_present())
        return s_intro_muted;
    if (mb_online_present())
        return s_online_muted;
    return false;
}

/* Advance the ramp target.  Separate from the getter on purpose: reading a gain
 * must never change it, which is the rule the map-load fade had to learn the
 * hard way. */
void Q2PX_MusicButtons_Tick(void)
{
    bool intro = mb_intro_present();
    bool want = mb_effective_mute();
    if (intro && !s_intro_seen && want) {
        /* A saved mute starts silent; later button/menu changes still ramp. */
        s_mute_state = true;
        s_mute_change_ms = Sys_Milliseconds() - MB_MUTE_RAMP_MS;
    } else if (want != s_mute_state) {
        s_mute_state = want;
        s_mute_change_ms = Sys_Milliseconds();
    }
    s_intro_seen = intro;
}

/* PURE. */
float Q2PX_MusicButtons_MuteGain(void)
{
    /* A disabled intro must be silent on its very first queued block too,
     * before the first per-frame Tick notices that the intro has started. */
    if (s_intro_muted && mb_intro_present() && !s_intro_seen)
        return 0;
    unsigned d = Sys_Milliseconds() - s_mute_change_ms;
    float t = d >= MB_MUTE_RAMP_MS ? 1.0f : (float)d / (float)MB_MUTE_RAMP_MS;
    float u = t * t * (3.0f - 2.0f * t);            /* smoothstep */
    return s_mute_state ? 1.0f - u : u;
}

/* ---- primitives ------------------------------------------------------ */

static uint32_t mb_rgba(float r, float g, float b, float a)
{
    if (a <= 0.0f) return MakeColor(0, 0, 0, 0);
    return MakeColor(Q_clip_uint8(Q_rint(r * 255.0f)),
                     Q_clip_uint8(Q_rint(g * 255.0f)),
                     Q_clip_uint8(Q_rint(b * 255.0f)),
                     Q_clip_uint8(Q_rint(Q_clipf(a, 0.0f, 1.0f) * 255.0f)));
}

/* One anti-aliased horizontal span.  Every shape below is a stack of these:
 * the vertical edges stay hard, which at a 34 px button is invisible, and the
 * horizontal ones are where roundness actually reads. */
static void mb_span(float xl, float xr, int y, uint32_t rgb_a)
{
    if (xr - xl <= 0.0f)
        return;
    uint8_t a = (rgb_a >> 24) & 0xff;
    if (!a)
        return;

    int ixl = (int)ceilf(xl);
    int ixr = (int)floorf(xr);

    /* The whole span inside one pixel - which is every row at the very top and
     * bottom of a circle.  Handled first and exactly: the two-edge form below
     * would paint that pixel twice, each time with a coverage larger than the
     * span itself, and the caps came out heavier than the sides. */
    if (ixl > ixr) {
        uint32_t c = (rgb_a & 0x00ffffff) |
                     ((uint32_t)Q_clip_uint8(Q_rint(a * (xr - xl))) << 24);
        R_DrawFill32(ixr, y, 1, 1, c);
        return;
    }

    if (ixr > ixl)
        R_DrawFill32(ixl, y, ixr - ixl, 1, rgb_a);

    float le = (float)ixl - xl;
    if (le > 0.004f) {
        uint32_t c = (rgb_a & 0x00ffffff) |
                     ((uint32_t)Q_clip_uint8(Q_rint(a * le)) << 24);
        R_DrawFill32(ixl - 1, y, 1, 1, c);
    }
    float re = xr - (float)ixr;
    if (re > 0.004f) {
        uint32_t c = (rgb_a & 0x00ffffff) |
                     ((uint32_t)Q_clip_uint8(Q_rint(a * re)) << 24);
        R_DrawFill32(ixr, y, 1, 1, c);
    }
}

static void mb_ellipse(float cx, float cy, float rx, float ry, uint32_t col)
{
    if (rx <= 0.0f || ry <= 0.0f)
        return;
    int y0 = (int)floorf(cy - ry);
    int y1 = (int)ceilf(cy + ry);
    for (int y = y0; y <= y1; y++) {
        float dy = ((float)y + 0.5f - cy) / ry;
        float t = 1.0f - dy * dy;
        if (t <= 0.0f)
            continue;
        float hw = rx * sqrtf(t);
        mb_span(cx - hw, cx + hw, y, col);
    }
}

static void mb_disc(float cx, float cy, float r, uint32_t col)
{
    mb_ellipse(cx, cy, r, r, col);
}

/* An annulus: two spans per row, so the interior stays untouched and the glow
 * behind it is not painted over. */
static void mb_ring(float cx, float cy, float r_out, float r_in, uint32_t col)
{
    if (r_out <= 0.0f)
        return;
    if (r_in <= 0.0f) {
        mb_disc(cx, cy, r_out, col);
        return;
    }
    int y0 = (int)floorf(cy - r_out);
    int y1 = (int)ceilf(cy + r_out);
    for (int y = y0; y <= y1; y++) {
        float dy = (float)y + 0.5f - cy;
        float to = r_out * r_out - dy * dy;
        if (to <= 0.0f)
            continue;
        float ho = sqrtf(to);
        float ti = r_in * r_in - dy * dy;
        if (ti <= 0.0f) {
            mb_span(cx - ho, cx + ho, y, col);
            continue;
        }
        float hi = sqrtf(ti);
        mb_span(cx - ho, cx - hi, y, col);
        mb_span(cx + hi, cx + ho, y, col);
    }
}

/* The same annulus with a notch cut out of the top, which is where the power
 * symbol's bar stands. */
static void mb_ring_gap(float cx, float cy, float r_out, float r_in,
                        float gap_half, uint32_t col)
{
    int y0 = (int)floorf(cy - r_out);
    int y1 = (int)ceilf(cy + r_out);
    for (int y = y0; y <= y1; y++) {
        float dy = (float)y + 0.5f - cy;
        float to = r_out * r_out - dy * dy;
        if (to <= 0.0f)
            continue;
        float ho = sqrtf(to);
        float ti = r_in * r_in - dy * dy;
        float hi = ti > 0.0f ? sqrtf(ti) : 0.0f;
        /* The notch is a straight vertical band above the centre, so the bar
         * sits in it with an even margin either side. */
        if (dy < 0.0f && gap_half > hi)
            hi = gap_half;
        if (hi >= ho)
            continue;
        mb_span(cx - ho, cx - hi, y, col);
        mb_span(cx + hi, cx + ho, y, col);
    }
}

/* A disc drawn in bands rather than single rows.  The bloom and the shadow
 * are large, very low-alpha shapes whose edges nobody can locate to a pixel, so
 * paying for one span per row out to three radii is wasted work - at this alpha
 * a two or three pixel band is indistinguishable and costs a third as much. */
static void mb_disc_soft(float cx, float cy, float r, uint32_t col, int step)
{
    if (r <= 0.0f)
        return;
    if (step < 1)
        step = 1;
    int y0 = (int)floorf(cy - r);
    int y1 = (int)ceilf(cy + r);
    for (int y = y0; y <= y1; y += step) {
        /* sample the circle at the middle of the band, not at its top edge */
        float dy = (float)y + 0.5f * (float)step - cy;
        float tt = r * r - dy * dy;
        if (tt <= 0.0f)
            continue;
        float hw = sqrtf(tt);
        int xl = (int)ceilf(cx - hw);
        int xr = (int)floorf(cx + hw);
        if (xr > xl)
            R_DrawFill32(xl, y, xr - xl, step, col);
    }
}

/* A slanted bar - the mute slash.  One span per row, so it is as smooth as
 * everything else here. */
static void mb_slash(float cx, float cy, float len, float half_w, uint32_t col)
{
    float h = len * 0.5f;
    int y0 = (int)floorf(cy - h);
    int y1 = (int)ceilf(cy + h);
    for (int y = y0; y <= y1; y++) {
        float dy = (float)y + 0.5f - cy;
        if (dy < -h || dy > h)
            continue;
        float x = cx + dy;                  /* 45 degrees */
        mb_span(x - half_w, x + half_w, y, col);
    }
}

/* ---- palette --------------------------------------------------------- */

typedef struct {
    float r, g, b;      /* the shimmer colour                              */
    float glow;         /* 0..1, how hard it is breathing                  */
} mb_tone_t;

/* One axis, deep blue to white, travelled unevenly.
 *
 * The first version wandered blue -> cyan -> white on two independent sines and
 * mostly changed brightness; he asked for "оттенками бело-синего", so the hue
 * now runs straight along that axis and the channels arrive at different rates:
 * blue is already high at the bottom of the breath, green follows, red arrives
 * last and only near the peak.  That is what makes the middle of the travel the
 * pale ice-blue rather than a grey. */
static mb_tone_t mb_tone(float seconds, bool alive)
{
    mb_tone_t t;
    if (!alive) {
        /* Muted: still blue, still lit, but no longer breathing.  A dead grey
         * would read as "broken" rather than "off". */
        t.r = 0.31f; t.g = 0.51f; t.b = 0.86f;
        t.glow = 0.28f;
        return t;
    }
    float breath = 0.5f + 0.5f * sinf(seconds * 1.12f);
    breath = breath * breath * (3.0f - 2.0f * breath);
    /* a faster, much smaller term so the peak sparkles instead of just sitting */
    float spark = 0.5f + 0.5f * sinf(seconds * 2.63f + 1.1f);
    float w = Q_clipf(breath * 0.84f + spark * 0.16f, 0.0f, 1.0f);

    t.r = 0.17f + 0.83f * w * w;        /* red last: it stays blue longer  */
    t.g = 0.40f + 0.60f * w;
    t.b = 0.88f + 0.12f * w;
    t.glow = 0.20f + 0.80f * w;
    return t;
}

/* ---- one button ------------------------------------------------------ */

static void mb_draw_note(float cx, float cy, float r, const mb_tone_t *t,
                         float a, bool muted)
{
    uint32_t ink = mb_rgba(t->r * 0.55f + 0.45f, t->g * 0.55f + 0.45f,
                           t->b * 0.55f + 0.45f, a * MB_INK);

    /* head, stem, flag - a quaver, drawn small enough to stay a symbol */
    mb_ellipse(cx - 0.22f * r, cy + 0.34f * r, 0.30f * r, 0.23f * r, ink);
    for (int y = (int)floorf(cy - 0.62f * r); y <= (int)ceilf(cy + 0.36f * r); y++)
        mb_span(cx + 0.02f * r, cx + 0.15f * r, y, ink);
    /* the flag: a short curved tail off the top of the stem */
    for (int i = 0; i <= 10; i++) {
        float u = (float)i / 10.0f;
        float x = cx + 0.15f * r + u * 0.34f * r;
        float y = cy - 0.62f * r + u * u * 0.40f * r;
        mb_disc(x, y, 0.085f * r, ink);
    }

    if (muted) {
        /* The slash sits on a dark shadow of itself so it stays legible over
         * the note it is crossing out. */
        mb_slash(cx, cy, 1.24f * r, 0.155f * r, mb_rgba(0.02f, 0.03f, 0.07f, a));
        mb_slash(cx, cy, 1.18f * r, 0.085f * r,
                 mb_rgba(t->r * 0.5f + 0.5f, t->g * 0.5f + 0.5f,
                         t->b * 0.5f + 0.5f, a));
    }
}

static void mb_draw_power(float cx, float cy, float r, const mb_tone_t *t,
                          float a)
{
    uint32_t ink = mb_rgba(t->r * 0.55f + 0.45f, t->g * 0.55f + 0.45f,
                           t->b * 0.55f + 0.45f, a * MB_INK);
    mb_ring_gap(cx, cy + 0.06f * r, 0.50f * r, 0.36f * r, 0.20f * r, ink);
    for (int y = (int)floorf(cy - 0.62f * r); y <= (int)ceilf(cy - 0.06f * r); y++)
        mb_span(cx - 0.07f * r, cx + 0.07f * r, y, ink);
}

static void mb_draw_button(mb_id_t id, const mb_slot_t *s, float seconds,
                           float menu_alpha, bool alive, bool muted, bool hot)
{
    mb_tone_t t = mb_tone(seconds, alive);
    menu_color_role_t role = (!alive || muted) ? MENU_COLOR_BUTTON_OFF
        : id == MB_INTRO_STOP ? MENU_COLOR_BUTTON_INTRO
        : id == MB_INTRO_SOUND ? MENU_COLOR_BUTTON_INTRO_MUSIC : MENU_COLOR_BUTTON_ONLINE;
    if (MenuColors_Custom(role)) {
        vec3_t rgb;
        MenuColors_RGB(role, rgb);
        float brightness = max(t.r, max(t.g, t.b));
        t.r=rgb[0]*brightness; t.g=rgb[1]*brightness; t.b=rgb[2]*brightness;
    }
    float r = (float)s->r;
    float cx = (float)s->cx + 0.5f;
    float cy = (float)s->cy + 0.5f;
    float a = menu_alpha;

    /* A short flash when it is pressed, so the click is felt even before the
     * sound answers. */
    unsigned since = Sys_Milliseconds() - s_press_ms[id];
    float press = s_press_ms[id] && since < 180u
                ? 1.0f - (float)since / 180.0f : 0.0f;
    float lift = (hot ? 0.30f : 0.0f) + press * 0.55f;
    float glow = Q_clipf(t.glow + lift, 0.0f, 1.6f);

    /* Bands for the big soft shapes: at three radii and two percent alpha the
     * eye cannot find a band edge, and this is what keeps a breathing bloom
     * affordable at menu resolution. */
    int band = (int)(r * 0.09f);
    if (band < 1) band = 1;
    if (band > 3) band = 3;

    /* The shadow answers the light.  It lengthens AND darkens with the glow, so
     * at the top of the breath the button visibly stands off the backdrop -
     * "заметная тень при максимальной яркости" - and at the bottom it is barely
     * there.  Every offset is a fraction of the radius, because the radius now
     * arrives in real pixels. */
    float drop = r * (0.10f + glow * 0.34f);
    mb_disc_soft(cx, cy + drop * 1.75f, r * 1.22f,
                 mb_rgba(0, 0.004f, 0.020f, a * (0.07f + 0.17f * glow)), band);
    mb_disc_soft(cx, cy + drop * 1.30f, r * 1.10f,
                 mb_rgba(0, 0.003f, 0.015f, a * (0.11f + 0.21f * glow)), band);
    mb_disc(cx, cy + drop, r * 1.00f,
            mb_rgba(0, 0.002f, 0.010f, a * (0.16f + 0.26f * glow)));

    /* Bloom: the halo swells as well as brightens.  A fixed-radius stack only
     * changed intensity, which reads as a lamp on a dimmer; growing the radius
     * with the light is what makes it read as bloom. */
    float swell = 1.0f + 0.42f * glow;
    static const float ring[10] = { 2.90f, 2.58f, 2.29f, 2.03f, 1.80f,
                                    1.60f, 1.44f, 1.30f, 1.18f, 1.08f };
    for (int i = 0; i < 10; i++) {
        float k = (float)(i + 1) / 10.0f;
        float al = a * glow * 0.052f * k * k * k;
        mb_disc_soft(cx, cy, r * ring[i] * swell,
                     mb_rgba(t.r, t.g, t.b, al), i < 6 ? band : 1);
    }

    /* Body: a lit rim over a glass interior you can see the menu through.
     *
     * The interior goes down first and the rim is a real annulus on top of it,
     * rather than the interior being painted over a full disc: two discs whose
     * radii round independently leave the rim a pixel thin at the top and
     * bottom, where an annulus has only a couple of rows to work with. */
    mb_disc(cx, cy, r * 0.94f, MenuColors_Get(MENU_COLOR_BUTTON_BACKGROUND, mb_rgba(0.05f, 0.10f, 0.18f, a * MB_GLASS)));
    mb_ring(cx, cy, r, r * 0.84f,
            mb_rgba(t.r, t.g, t.b, a * (0.50f + 0.34f * glow)));
    /* a highlight along the inner edge, so it reads as a physical dome */
    mb_ring(cx, cy - r * 0.08f, r * 0.80f, r * 0.71f,
            mb_rgba(t.r, t.g, t.b, a * 0.18f * glow));

    if (id == MB_INTRO_STOP)
        mb_draw_power(cx, cy, r, &t, a);
    else
        mb_draw_note(cx, cy, r, &t, a, muted);
}

/* ---- layout ---------------------------------------------------------- */

/* Lays the visible buttons out in a row to the right of the wordmark, centred
 * on it.  Returns how many are showing. */
static int mb_layout(int logo_x, int logo_y, int logo_w, int logo_h)
{
    bool intro = mb_intro_present();
    bool online = mb_online_present();

    for (int i = 0; i < MB_COUNT; i++)
        s_slot[i].visible = false;

    int order[MB_COUNT];
    int n = 0;
    if (intro) {
        order[n++] = MB_INTRO_SOUND;
        order[n++] = MB_INTRO_STOP;
    }
    /* The Intro and the online player cannot both own the stream, but if they
     * ever do the layout must not stack one on top of the other. */
    if (online)
        order[n++] = MB_ONLINE_SOUND;
    if (!n)
        return 0;

    int step = MB_RADIUS * 2 + MB_GAP;
    int x = logo_x + logo_w + MB_LOGO_GAP + MB_RADIUS;
    int y = logo_y + logo_h / 2;

    for (int i = 0; i < n; i++) {
        mb_slot_t *s = &s_slot[order[i]];
        s->visible = true;
        s->cx = x + i * step;
        s->cy = y;
        s->r = MB_RADIUS;
    }
    return n;
}

/* ---- public ---------------------------------------------------------- */

void Q2PX_MusicButtons_DrawPreview(int x, int y)
{
    float scale = uis.scale > 0 ? uis.scale : 1;
    float px = 1 / scale;
    float seconds = (Sys_Milliseconds() % 120000u) * .001f;
    R_SetScale(1);
    /* Read-only samples; never replace main-screen hit boxes or toggle sound. */
    for (int i=0;i<6;i++) {
        mb_slot_t sample = {.visible=true, .cx=Q_rint((x+(i-2.5f)*42)*px),
            .cy=Q_rint(y*px), .r=Q_rint(11*px)};
        mb_draw_button(i%3,&sample,seconds,1,i<3,i>=3,false);
    }
    R_SetScale(scale);
}

void Q2PX_MusicButtons_Draw(int logo_x, int logo_y, int logo_w, int logo_h,
                            double visual_seconds, float menu_alpha)
{
    s_draw_calls++;
    s_last_visible = mb_layout(logo_x, logo_y, logo_w, logo_h);
    if (!s_last_visible)
        return;
    s_last_draw_ms = Sys_Milliseconds();

    /* The Intro's own visual clock when it is running, so the buttons breathe
     * with the logo rather than beside it.  Otherwise a clock of our own,
     * accumulated rather than derived from Sys_Milliseconds directly: a float
     * seconds-since-boot loses millisecond resolution after a few hours and the
     * shimmer would start to stutter on a machine left running. */
    static float free_clock;
    static unsigned free_last;
    unsigned now = Sys_Milliseconds();
    unsigned dt = free_last ? now - free_last : 0;
    if (dt > 250u)
        dt = 250u;                      /* a load, or a minimised window */
    free_clock += (float)dt * 0.001f;
    if (free_clock > 100000.0f)
        free_clock -= 100000.0f;
    free_last = now ? now : 1;

    float seconds = visual_seconds > 0.0 ? (float)visual_seconds : free_clock;

    s_hot = -1;
    for (int i = 0; i < MB_COUNT; i++) {
        if (!s_slot[i].visible)
            continue;
        int dx = uis.mouseCoords[0] - s_slot[i].cx;
        int dy = uis.mouseCoords[1] - s_slot[i].cy;
        if (dx * dx + dy * dy <= (s_slot[i].r + 2) * (s_slot[i].r + 2))
            s_hot = i;
    }

    /* Rasterise in REAL pixels, not in menu-logical ones.
     *
     * "обрезана сверху и снизу - как ножом по кругу провели": on his window the
     * UI scale is about a quarter, so one logical row is four physical rows,
     * and a circle built out of horizontal spans has its caps - the rows whose
     * coverage is a fraction of a row - collapse to nothing.  What is left is a
     * disc with the top and bottom sliced off, which is exactly what he saw.
     *
     * Drawn at scale 1 the same circle gets four times the rows and true
     * per-pixel coverage, so the caps are caps.  The layout stays in logical
     * space - that is where the mouse lives - and only the drawing converts. */
    float ui_scale = uis.scale > 0.0f ? uis.scale : 1.0f;
    float px = 1.0f / ui_scale;
    R_SetScale(1.0f);

    int last_x = 0, row_y = 0;
    for (int i = 0; i < MB_COUNT; i++) {
        if (!s_slot[i].visible)
            continue;
        bool muted = (i == MB_ONLINE_SOUND) ? s_online_muted : s_intro_muted;
        bool alive = (i == MB_INTRO_STOP) || !muted;
        mb_slot_t phys = {
            .visible = true,
            .cx = Q_rint((float)s_slot[i].cx * px),
            .cy = Q_rint((float)s_slot[i].cy * px),
            .r  = Q_rint((float)s_slot[i].r * px),
        };
        /* A phase offset per slot: three buttons pulsing in lockstep read as
         * one blinking object rather than three lit ones. */
        mb_draw_button((mb_id_t)i, &phys, seconds + (float)i * 0.85f,
                       menu_alpha, alive, muted, s_hot == i);
        last_x = s_slot[i].cx;
        row_y = s_slot[i].cy;
    }

    R_SetScale(ui_scale);

    /* What the one under the cursor does.  Its own label rather than the menu
     * status footer: these are not menu items, and borrowing the footer would
     * fight the row-focus logic that owns it. */
    const char *hint = Q2PX_MusicButtons_HotHint();
    if (hint && *hint) {
        int first_x = 0;
        for (int i = 0; i < MB_COUNT; i++)
            if (s_slot[i].visible) { first_x = s_slot[i].cx; break; }
        R_SetAlpha(menu_alpha * 0.92f);
        UI_DrawString((first_x + last_x) / 2, row_y + MB_RADIUS + 12,
                      UI_CENTER, hint);
        R_SetAlpha(1.0f);
    }
}

/* What the button under the cursor does, for the menu status line. */
const char *Q2PX_MusicButtons_HotHint(void)
{
    bool ru = CL_MenuRussianDisplayEnabled();
    switch (s_hot) {
    case MB_INTRO_SOUND:
        if (s_intro_muted)
            return ru ? "Включить музыку интро (запоминается)"
                      : "Enable intro music (saved preference)";
        return ru ? "Выключить музыку интро (запоминается)" : "Mute intro music (saved preference)";
    case MB_INTRO_STOP:
        return ru ? "Завершить вступление (плавно)"
                  : "End the intro (fades out)";
    case MB_ONLINE_SOUND:
        if (s_online_muted)
            return ru ? "Включить звук онлайн-музыки"
                      : "Turn the online music back on";
        return ru ? "Выключить звук онлайн-музыки" : "Mute the online music";
    default:
        return NULL;
    }
}

void Q2PX_MusicButtons_ExtendBounds(vrect_t *rect)
{
    for (int i = 0; i < MB_COUNT; i++) {
        if (s_slot[i].visible)
            rect->width = max(rect->width, s_slot[i].cx + s_slot[i].r + 3 - rect->x);
    }
}

bool Q2PX_MusicButtons_Click(int x, int y)
{
    for (int i = 0; i < MB_COUNT; i++) {
        if (!s_slot[i].visible)
            continue;
        int dx = x - s_slot[i].cx;
        int dy = y - s_slot[i].cy;
        if (dx * dx + dy * dy > (s_slot[i].r + 2) * (s_slot[i].r + 2))
            continue;

        s_press_ms[i] = Sys_Milliseconds();
        if (!s_press_ms[i])
            s_press_ms[i] = 1;
        s_clicks[i]++;

        switch (i) {
        case MB_INTRO_SOUND:
            s_intro_muted = !s_intro_muted;
            if (s_intro_music)
                Cvar_SetByVar(s_intro_music, s_intro_muted ? "0" : "1", FROM_MENU);
            break;
        case MB_ONLINE_SOUND:
            s_online_muted = !s_online_muted;
            break;
        case MB_INTRO_STOP:
            /* Fades over the same few seconds a map load takes it out in - he
             * asked for "плавно прекращается полностью", and that ending is
             * already built and already accepted. */
            OGG_StartupIntroUserDismiss();
            /* Keep the intro silent through its remaining fade. The effective
             * mute selects the online flag once the intro is actually over. */
            break;
        }
        return true;
    }
    return false;
}

/* Rebind after sound startup and discard obsolete hit areas. Mute is user
 * intent, not an OpenAL resource: keep it across restart, device/provider
 * changes, sound-off/on and bridge startup/fallback. Static online state starts
 * unmuted once per client process. Intro intent is the existing saved cvar. */
void Q2PX_MusicButtons_Reset(void)
{
    s_intro_music = Cvar_Get("cl_q2prox_startup_intro_music", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    s_intro_music->changed = mb_intro_music_changed;
    s_intro_muted = !s_intro_music->integer;
    s_intro_seen = false;
    /* A new backend must inherit the target immediately, including a restart
     * during the 200 ms button ramp. It must never fade in a muted source. */
    s_mute_state = mb_effective_mute();
    s_mute_change_ms = Sys_Milliseconds() - MB_MUTE_RAMP_MS;
    s_hot = -1;
    for (int i = 0; i < MB_COUNT; i++) {
        s_slot[i].visible = false;
        s_press_ms[i] = 0;
    }
}

/* ---- diagnostics ----------------------------------------------------- */

static const char *mb_name(int id)
{
    switch (id) {
    case MB_INTRO_SOUND:  return "intro-sound";
    case MB_INTRO_STOP:   return "intro-stop";
    case MB_ONLINE_SOUND: return "online-sound";
    default:              return "?";
    }
}

/* What the buttons DID, not what they are configured to do.  The draw counter
 * and the last laid-out rects are the only honest answer to "is it on the
 * screen", and the click counters are the only honest answer to "did the press
 * reach the action". */
void Q2PX_MusicButtons_Info_f(void)
{
    Com_Printf("music buttons: %u draw call%s", s_draw_calls,
               s_draw_calls == 1 ? "" : "s");
    if (s_last_draw_ms)
        Com_Printf(", last laid out %u ms ago",
                   Sys_Milliseconds() - s_last_draw_ms);
    Com_Printf("\n");
    Com_Printf("  sources: intro %s, online stream state %d\n",
               mb_intro_present() ? "presenting" : "idle",
               OnlineMusic_StreamState());
    /* Where they can be drawn at all: the buttons live beside the main-menu
     * wordmark, so no main menu means no buttons, and saying so is more useful
     * than a zero with no explanation. */
    Com_Printf("  menu: %s, active page \"%s\"\n",
               uis.activeMenu ? "open" : "closed",
               uis.activeMenu && uis.activeMenu->name ? uis.activeMenu->name
                                                      : "-");
    Com_Printf("  mute: intro %s, online %s, gain now %.3f\n",
               s_intro_muted ? "ON" : "off",
               s_online_muted ? "ON" : "off",
               Q2PX_MusicButtons_MuteGain());
    if (!s_last_visible) {
        Com_Printf("  nothing laid out: no source is playing, so no button is "
                   "drawn and none can be clicked\n");
        return;
    }
    for (int i = 0; i < MB_COUNT; i++) {
        if (!s_slot[i].visible)
            continue;
        Com_Printf("  %-13s centre %4d,%4d r %d   %u click%s\n",
                   mb_name(i), s_slot[i].cx, s_slot[i].cy, s_slot[i].r,
                   s_clicks[i], s_clicks[i] == 1 ? "" : "s");
    }
}

/* The click he heard: a map load ending its ramp on a muted stream.
 *
 * The assertion is on the number handed to the backend, not on the mute flag -
 * the flag was always right; what leaked was one gain write that did not
 * consult it.  Reset is driven directly so the case is deterministic and takes
 * no time, and the ramp is left where a real load leaves it. */
void Q2PX_MusicButtons_MuteProbe_f(void)
{
    int failures = 0;
    bool saved_intro = s_intro_muted, saved_online = s_online_muted;

    /* Mute, and let the ramp finish travelling to zero. */
    s_online_muted = true;
    s_intro_muted = true;
    s_mute_state = true;
    s_mute_change_ms = Sys_Milliseconds() - MB_MUTE_RAMP_MS - 1;

    float held = Q2PX_MusicButtons_MuteGain();
    if (held != 0.0f) {
        Com_Printf("[MUTEPROBE] FAIL a settled mute is not silent (%.3f)\n", held);
        failures++;
    }

    /* This is what a map load does when its ramp is over. */
    S_Q2PX_MapLoadFadeReset();
    float after = S_Q2PX_LastRawGain();
    Com_Printf("[MUTEPROBE] gain handed to the stream by the reset: %.3f\n", after);
    if (after != 0.0f) {
        Com_Printf("[MUTEPROBE] FAIL the reset walked over the mute - that is "
                   "the click he heard on every map load\n");
        failures++;
    }

    /* And the ordinary tick must not undo it either. */
    S_Q2PX_MapLoadFadeApply();
    float ticked = S_Q2PX_LastRawGain();
    if (ticked != 0.0f) {
        Com_Printf("[MUTEPROBE] FAIL the next tick raised a muted stream to "
                   "%.3f\n", ticked);
        failures++;
    }

    /* Unmuted, the same sequence has to come back to full. */
    s_online_muted = false;
    s_intro_muted = false;
    s_mute_state = false;
    s_mute_change_ms = Sys_Milliseconds() - MB_MUTE_RAMP_MS - 1;
    S_Q2PX_MapLoadFadeReset();
    float restored = S_Q2PX_LastRawGain();
    Com_Printf("[MUTEPROBE] gain after an unmuted reset: %.3f\n", restored);
    if (restored != 1.0f) {
        Com_Printf("[MUTEPROBE] FAIL the stream was left quiet with nothing "
                   "muted\n");
        failures++;
    }

    s_intro_muted = saved_intro;
    s_online_muted = saved_online;
    Q2PX_MusicButtons_Tick();
    Com_Printf("[MUTEPROBE] %s (%d failure%s)\n",
               failures ? "RED" : "GREEN", failures, failures == 1 ? "" : "s");
}

/* Presses the named button through the very same entry point the mouse uses,
 * at the centre of the rect the draw path actually laid out - so a pass proves
 * the hit area, not a parallel code path invented for the test. */
void Q2PX_MusicButtons_Test_f(void)
{
    if (Cmd_Argc() < 2) {
        Com_Printf("usage: cl_music_buttons_test "
                   "<intro-sound|intro-stop|online-sound>\n");
        return;
    }
    const char *want = Cmd_Argv(1);
    for (int i = 0; i < MB_COUNT; i++) {
        if (Q_stricmp(want, mb_name(i)))
            continue;
        if (!s_slot[i].visible) {
            Com_Printf("[MBTEST] %s is not on the screen right now, so there is "
                       "nothing to press\n", want);
            return;
        }
        unsigned before = s_clicks[i];
        bool took = Q2PX_MusicButtons_Click(s_slot[i].cx, s_slot[i].cy);
        Com_Printf("[MBTEST] %s: claimed=%d clicks %u->%u, mute gain %.3f\n",
                   want, (int)took, before, s_clicks[i],
                   Q2PX_MusicButtons_MuteGain());
        return;
    }
    Com_Printf("[MBTEST] no such button: %s\n", want);
}
