/* Console-local storage/filter policy. No renderer, wire format or log changes. */
#pragma once

typedef enum {
    CON_TAB_ALL, CON_TAB_CHAT, CON_TAB_PLAYERS, CON_TAB_SERVER,
    CON_TAB_SYSTEM, CON_TAB_COMMANDS, CON_TAB_ALERTS, CON_TAB_DEBUG,
    CON_TAB_COUNT
} con_tab_t;

#define CON_CATEGORY(tab) (1u << (tab))

/* Compact UI baseline, independent from log glyph size. con_scale still
 * scales the whole console; drawing and picking share these exact metrics. */
#define CON_TAB_TEXT_ZOOM     0.625f
#define CON_TOOLBAR_TEXT_ZOOM 0.5f
#define CON_BUTTON_PAD_X      4
#define CON_BUTTON_PAD_Y      2
#define CON_BUTTON_GAP        2

static int ConButtons_Cell(int cell, float zoom)
{
    float value = cell * zoom;
    int rounded = (int)value;
    return rounded + (value > rounded);
}

static int ConButtons_Width(int glyphs, int cell, float zoom)
{
    return glyphs * ConButtons_Cell(cell, zoom) + 2 * CON_BUTTON_PAD_X;
}

static int ConButtons_Lines(int glyphs, int width, int cell, float zoom)
{
    int columns = (width - 2 * CON_BUTTON_PAD_X) / ConButtons_Cell(cell, zoom);
    if (columns < 1) columns = 1;
    int lines = (glyphs + columns - 1) / columns;
    return lines < 1 ? 1 : lines > 2 ? 2 : lines;
}

static int ConButtons_Height(int cell, float zoom, int lines)
{
    return lines * ConButtons_Cell(cell, zoom) + 2 * CON_BUTTON_PAD_Y;
}

static float ConButtons_Alpha(float alpha)
{
    return alpha < 0.1f ? 0.1f : alpha > 1.0f ? 1.0f : alpha;
}

static bool ConTabs_Matches(unsigned categories, int mode, con_tab_t tab)
{
    return !mode || tab == CON_TAB_ALL || (categories & CON_CATEGORY(tab));
}

static bool ConTabs_TranslatorAllowed(int mode, con_tab_t tab)
{
    return !mode || tab == CON_TAB_CHAT;
}
