/* HF3: Windows-installed and local TTF/OTF menu fonts. DirectWrite is loaded
 * only on explicit use, so default Jost and non-Windows builds stay unchanged. */
#include "ui.h"
#include "menu_font_native.h"

#ifdef _WIN32
#define COBJMACROS
#include <windows.h>
#include <dwrite.h>

static const GUID font_factory_iid = {0xb859ee5a,0xd838,0x4b5b,{0xa2,0xe8,0x1a,0xdc,0x7d,0x93,0xdb,0x48}};
typedef HRESULT (WINAPI *font_factory_fn)(DWRITE_FACTORY_TYPE, REFIID, IUnknown **);

static bool open_factory(HMODULE *module, IDWriteFactory **factory)
{
    *module = LoadLibraryW(L"dwrite.dll");
    if (!*module) return false;
    font_factory_fn create = (font_factory_fn)(void *)GetProcAddress(*module, "DWriteCreateFactory");
    if (create && SUCCEEDED(create(DWRITE_FACTORY_TYPE_ISOLATED, &font_factory_iid, (IUnknown **)factory)))
        return true;
    FreeLibrary(*module);
    *module = NULL;
    return false;
}

static bool wide(const char *text, WCHAR *out, int count)
{
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, out, count) > 0;
}

static IDWriteFontFace *system_face(IDWriteFactory *factory, const WCHAR *name, bool bold)
{
    IDWriteFontCollection *collection = NULL;
    IDWriteFontFamily *family = NULL;
    IDWriteFont *font = NULL;
    IDWriteFontFace *face = NULL;
    UINT32 index = 0;
    BOOL exists = FALSE;
    if (FAILED(IDWriteFactory_GetSystemFontCollection(factory, &collection, FALSE))) goto done;
    if (FAILED(IDWriteFontCollection_FindFamilyName(collection, name, &index, &exists)) || !exists) goto done;
    if (FAILED(IDWriteFontCollection_GetFontFamily(collection, index, &family))) goto done;
    if (FAILED(IDWriteFontFamily_GetFirstMatchingFont(family, bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &font))) goto done;
    IDWriteFont_CreateFontFace(font, &face);
done:
    if (font) IDWriteFont_Release(font);
    if (family) IDWriteFontFamily_Release(family);
    if (collection) IDWriteFontCollection_Release(collection);
    return face;
}

static bool file_path(const char *root, const char *name, WCHAR *path, int size)
{
    char utf8[MAX_OSPATH];
    if (!root || !*root) return false;
    if (Q_snprintf(utf8, sizeof(utf8), "%s/baseq2/q2pro-x/fonts/%s", root, name) >= sizeof(utf8)) return false;
    return wide(utf8, path, size);
}

static bool font_file_name(const char *name)
{
    size_t n = strlen(name);
    return n > 4 && !strpbrk(name, "/\\:") &&
        (!Q_stricmp(name + n - 4, ".ttf") || !Q_stricmp(name + n - 4, ".otf"));
}

static IDWriteFontFace *file_face(IDWriteFactory *factory, const char *name)
{
    WCHAR path[MAX_OSPATH], absolute[MAX_OSPATH];
    IDWriteFontFile *file = NULL;
    IDWriteFontFace *face = NULL;
    BOOL supported = FALSE;
    DWRITE_FONT_FILE_TYPE file_type;
    DWRITE_FONT_FACE_TYPE face_type;
    UINT32 faces = 0;
    if (!font_file_name(name)) return NULL;
    if (!file_path(Cvar_VariableString("homedir"), name, path, q_countof(path)) || GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        if (!file_path(Cvar_VariableString("basedir"), name, path, q_countof(path))) return NULL;
    }
    DWORD length = GetFullPathNameW(path, q_countof(absolute), absolute, NULL);
    if (!length || length >= q_countof(absolute)) return NULL;
    if (FAILED(IDWriteFactory_CreateFontFileReference(factory, absolute, NULL, &file))) return NULL;
    if (SUCCEEDED(IDWriteFontFile_Analyze(file, &supported, &file_type, &face_type, &faces)) && supported && faces)
        IDWriteFactory_CreateFontFace(factory, face_type, 1, &file, 0, DWRITE_FONT_SIMULATIONS_NONE, &face);
    IDWriteFontFile_Release(file);
    return face;
}

/* Check the actual face before fallback: icon/symbol fonts must not become
 * selectable merely because Segoe UI can supply their missing alphabet. */
static unsigned face_languages(IDWriteFontFace *face)
{
    if (!face || IDWriteFontFace_IsSymbolFont(face)) return 0;
    UINT32 cp[66]; UINT16 glyph[66];
    unsigned languages = 0;
    for (int i = 0; i < 52; i++) cp[i] = i < 26 ? 'A' + i : 'a' + i - 26;
    if (SUCCEEDED(IDWriteFontFace_GetGlyphIndices(face, cp, 52, glyph))) {
        bool complete = true;
        for (int i = 0; i < 52; i++) if (!glyph[i]) complete = false;
        if (complete) languages |= NATIVE_FONT_EN;
    }
    for (int i = 0; i < 64; i++) cp[i] = 0x410 + i;
    cp[64] = 0x401; cp[65] = 0x451; /* Ё, ё are part of Russian. */
    if (SUCCEEDED(IDWriteFontFace_GetGlyphIndices(face, cp, 66, glyph))) {
        bool complete = true;
        for (int i = 0; i < 66; i++) if (!glyph[i]) complete = false;
        if (complete) languages |= NATIVE_FONT_RU;
    }
    return languages;
}

bool UI_NativeFont_Build(int source, const char *name, bool bold,
                         native_menu_glyph_t *glyphs, int count,
                         byte **pixels, float *ascent, float *line_height)
{
    HMODULE module = NULL;
    IDWriteFactory *factory = NULL;
    IDWriteFontFace *face = NULL, *fallback = NULL;
    WCHAR family[256];
    bool ok = false;
    int x = 2, y = 2, row_height = 0, missing = 0;
    byte *rgba = NULL;
    const float em = 64.0f;
    *pixels = NULL;
    if (!open_factory(&module, &factory)) return false;
    if (source == 2 && wide(name, family, q_countof(family))) face = system_face(factory, family, bold);
    if (source == 3) face = file_face(factory, name);
    if (!face_languages(face)) goto done;
    fallback = system_face(factory, L"Segoe UI", bold);
    if (!fallback) fallback = system_face(factory, L"Arial", bold);
    DWRITE_FONT_METRICS metrics;
    IDWriteFontFace_GetMetrics(face, &metrics);
    if (!metrics.designUnitsPerEm) goto done;
    *ascent = em * metrics.ascent / metrics.designUnitsPerEm;
    *line_height = em * (metrics.ascent + metrics.descent) / metrics.designUnitsPerEm;
    if (*line_height < 16 || *line_height > 256) goto done;
    rgba = Z_Mallocz(MENU_FONT_ATLAS_SIZE * MENU_FONT_ATLAS_SIZE * 4);
    /* White RGB in transparent padding avoids dark bilinear fringes. */
    for (int i = 0; i < MENU_FONT_ATLAS_SIZE * MENU_FONT_ATLAS_SIZE; i++)
        rgba[i * 4] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = 255;
    for (int i = 0; i < count; i++) {
        native_menu_glyph_t *g = &glyphs[i];
        UINT16 index = 0;
        IDWriteFontFace *selected = face;
        IDWriteFontFace_GetGlyphIndices(selected, &g->cp, 1, &index);
        if (!index && fallback) {
            selected = fallback;
            IDWriteFontFace_GetGlyphIndices(selected, &g->cp, 1, &index);
            if (index) missing++;
        }
        if (!index) { UINT32 cp = '?'; IDWriteFontFace_GetGlyphIndices(selected, &cp, 1, &index); }
        if (!index) goto done;
        DWRITE_GLYPH_METRICS gm;
        DWRITE_FONT_METRICS fm;
        IDWriteFontFace_GetMetrics(selected, &fm);
        if (FAILED(IDWriteFontFace_GetDesignGlyphMetrics(selected, &index, 1, &gm, FALSE)) || !fm.designUnitsPerEm) goto done;
        g->adv = em * gm.advanceWidth / fm.designUnitsPerEm;
        DWRITE_GLYPH_RUN run = { .fontFace = selected, .fontEmSize = em, .glyphCount = 1, .glyphIndices = &index };
        IDWriteGlyphRunAnalysis *analysis = NULL;
        if (FAILED(IDWriteFactory_CreateGlyphRunAnalysis(factory, &run, 1, NULL, DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC,
                DWRITE_MEASURING_MODE_NATURAL, 0, 0, &analysis))) goto done;
        RECT bounds = {0};
        HRESULT hr = IDWriteGlyphRunAnalysis_GetAlphaTextureBounds(analysis, DWRITE_TEXTURE_CLEARTYPE_3x1, &bounds);
        g->w = bounds.right - bounds.left;
        g->h = bounds.bottom - bounds.top;
        g->xoff = bounds.left;
        g->yoff = *ascent + bounds.top;
        if (FAILED(hr) || g->w < 0 || g->h < 0 || g->w > 256 || g->h > 256) { IDWriteGlyphRunAnalysis_Release(analysis); goto done; }
        if (x + g->w + 2 > MENU_FONT_ATLAS_SIZE) { x = 2; y += row_height + 4; row_height = 0; }
        if (y + g->h + 2 > MENU_FONT_ATLAS_SIZE) { IDWriteGlyphRunAnalysis_Release(analysis); goto done; }
        g->s = x; g->t = y;
        if (g->w && g->h) {
            size_t size = (size_t)g->w * g->h * 3;
            byte *alpha = Z_Malloc(size);
            hr = IDWriteGlyphRunAnalysis_CreateAlphaTexture(analysis, DWRITE_TEXTURE_CLEARTYPE_3x1, &bounds, alpha, size);
            if (SUCCEEDED(hr)) for (int yy = 0; yy < g->h; yy++) for (int xx = 0; xx < g->w; xx++) {
                byte *src = alpha + (yy * g->w + xx) * 3;
                byte *dst = rgba + ((y + yy) * MENU_FONT_ATLAS_SIZE + x + xx) * 4;
                dst[0] = dst[1] = dst[2] = 255;
                dst[3] = (src[0] + src[1] + src[2] + 1) / 3;
            }
            Z_Free(alpha);
        }
        IDWriteGlyphRunAnalysis_Release(analysis);
        if (FAILED(hr)) goto done;
        x += g->w + 4;
        row_height = max(row_height, g->h);
    }
    if (missing && count == 185) Com_Printf("Menu font: %d missing glyphs supplied by the Windows fallback font.\n", missing);
    *pixels = rgba; rgba = NULL; ok = true;
done:
    Z_Free(rgba);
    if (fallback) IDWriteFontFace_Release(fallback);
    if (face) IDWriteFontFace_Release(face);
    IDWriteFactory_Release(factory);
    FreeLibrary(module);
    return ok;
}

#define FONT_LIST_LIMIT 2048
static void append_name(native_font_entry_t *list, int *count, const WCHAR *name, unsigned languages)
{
    char utf8[512];
    if (*count >= FONT_LIST_LIMIT || !WideCharToMultiByte(CP_UTF8, 0, name, -1, utf8, sizeof(utf8), NULL, NULL)) return;
    for (int i = 0; i < *count; i++) if (!Q_stricmp(list[i].name, utf8)) return;
    list[(*count)++] = (native_font_entry_t){ Z_CopyString(utf8), languages };
}
static int compare_names(const void *a, const void *b)
{ return Q_stricmp(((const native_font_entry_t *)a)->name, ((const native_font_entry_t *)b)->name); }

native_font_entry_t *UI_NativeFont_List(int source, bool bold, int *count)
{
    native_font_entry_t *list = Z_Mallocz(sizeof(*list) * FONT_LIST_LIMIT);
    *count = 0;
    if (source == 2) {
        HMODULE module = NULL;
        IDWriteFactory *factory = NULL;
        IDWriteFontCollection *collection = NULL;
        if (!open_factory(&module, &factory)) return list;
        if (SUCCEEDED(IDWriteFactory_GetSystemFontCollection(factory, &collection, TRUE))) {
            UINT32 n = IDWriteFontCollection_GetFontFamilyCount(collection);
            for (UINT32 i = 0; i < n && *count < FONT_LIST_LIMIT; i++) {
                IDWriteFontFamily *family = NULL;
                IDWriteLocalizedStrings *names = NULL;
                if (FAILED(IDWriteFontCollection_GetFontFamily(collection, i, &family))) continue;
                IDWriteFont *font = NULL;
                IDWriteFontFace *face = NULL;
                unsigned languages = 0;
                if (SUCCEEDED(IDWriteFontFamily_GetFirstMatchingFont(family,
                        bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                        DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &font))) {
                    IDWriteFont_CreateFontFace(font, &face);
                    languages = face_languages(face);
                }
                if (face) IDWriteFontFace_Release(face);
                if (font) IDWriteFont_Release(font);
                if (!languages) { IDWriteFontFamily_Release(family); continue; }
                if (SUCCEEDED(IDWriteFontFamily_GetFamilyNames(family, &names))) {
                    UINT32 index = 0; BOOL exists = FALSE; WCHAR name[256];
                    IDWriteLocalizedStrings_FindLocaleName(names, L"en-us", &index, &exists);
                    if (!exists) index = 0;
                    if (SUCCEEDED(IDWriteLocalizedStrings_GetString(names, index, name, q_countof(name)))) append_name(list, count, name, languages);
                    IDWriteLocalizedStrings_Release(names);
                }
                IDWriteFontFamily_Release(family);
            }
            IDWriteFontCollection_Release(collection);
        }
        IDWriteFactory_Release(factory); FreeLibrary(module);
    } else {
        HMODULE module = NULL;
        IDWriteFactory *factory = NULL;
        if (!open_factory(&module, &factory)) return list;
        const char *roots[] = { Cvar_VariableString("homedir"), Cvar_VariableString("basedir") };
        for (int i = 0; i < 2; i++) {
            WCHAR path[MAX_OSPATH]; WIN32_FIND_DATAW data;
            if (!file_path(roots[i], "*", path, q_countof(path))) continue;
            HANDLE h = FindFirstFileW(path, &data);
            if (h == INVALID_HANDLE_VALUE) continue;
            do {
                char utf8[512];
                if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                    WideCharToMultiByte(CP_UTF8, 0, data.cFileName, -1, utf8, sizeof(utf8), NULL, NULL) && font_file_name(utf8)) {
                    IDWriteFontFace *face = file_face(factory, utf8);
                    unsigned languages = face_languages(face);
                    if (languages) append_name(list, count, data.cFileName, languages);
                    if (face) IDWriteFontFace_Release(face);
                }
            } while (FindNextFileW(h, &data));
            FindClose(h);
        }
        IDWriteFactory_Release(factory); FreeLibrary(module);
    }
    qsort(list, *count, sizeof(*list), compare_names);
    return list;
}
#else
bool UI_NativeFont_Build(int source, const char *name, bool bold, native_menu_glyph_t *glyphs,
    int count, byte **pixels, float *ascent, float *line_height) { *pixels = NULL; return false; }
native_font_entry_t *UI_NativeFont_List(int source, bool bold, int *count) { *count = 0; return NULL; }
#endif
