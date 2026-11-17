/* HF3: native font rasterization; no renderer or menu ownership here. */
#pragma once

typedef struct {
    uint32_t cp;
    int s, t, w, h;
    float xoff, yoff, adv;
} native_menu_glyph_t;

#define MENU_FONT_ATLAS_SIZE 2048
bool UI_NativeFont_Build(int source, const char *name, bool bold,
                         native_menu_glyph_t *glyphs, int count,
                         byte **pixels, float *ascent, float *line_height);
enum { NATIVE_FONT_EN = 1, NATIVE_FONT_RU = 2 };
typedef struct {
    char *name;
    unsigned languages; /* Complete alphabets in this face, before fallback. */
} native_font_entry_t;
/* The caller owns returned names/list (Z_Free). Enumerate only on picker open. */
native_font_entry_t *UI_NativeFont_List(int source, bool bold, int *count);

