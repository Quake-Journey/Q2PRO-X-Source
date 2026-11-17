/* Server rows must use the chosen face without changing Quake byte semantics. */
#include "../src/client/interface_font.c"
#include <assert.h>

static uint32_t tint, expected_tint;
static int native_draws, legacy_draws, string_draws, expected_byte, expected_x, expected_flags;
void Com_Error(error_type_t type, const char *fmt, ...) { abort(); }
void Com_LPrintf(print_type_t type, const char *fmt, ...) {}
void CustomFont_Init(void) {}
void CustomFont_VidRestart(void) {}
cvar_t *Cvar_Get(const char *name, const char *value, int flags) { return NULL; }
uint32_t R_GetColor(void) { return tint; }
void R_SetColor(uint32_t color) { tint = color; }
qhandle_t R_RegisterImage(const char *name, imagetype_t type, imageflags_t flags) { return 0; }
void R_DrawStretchPicUV(float x,float y,float w,float h,float a,float b,float c,float d,qhandle_t image) { assert(false); }
bool CustomFont_DrawByte(custom_font_role_t role, float x, float y, int c, int w, int h)
{
    assert(role == CUSTOM_FONT_BROWSER && w == 8 && h == 8 && y == 10);
    assert(c == (expected_byte & 127) && x == expected_x && tint == expected_tint);
    native_draws++; return true;
}
void R_DrawChar(int x, int y, int flags, int c, qhandle_t font)
{
    assert(c == expected_byte && x == expected_x && y == 10 && flags == expected_flags);
    legacy_draws++;
}
int R_DrawString(int x,int y,int flags,size_t n,const char *s,qhandle_t font)
{
    assert(flags == expected_flags);
    string_draws++; return x + min(strlen(s), n) * 8;
}
int main(void)
{
    cvar_t mode = {.integer=2}; cl_browser_font_mode = &mode;
    const uint32_t original = MakeColor(123, 75, 19, 83);
    for (int custom=0;custom<2;custom++) for (int c=1;c<256;c++) {
        char text[]={(char)c,0};
        tint=original; expected_byte=c; expected_x=23;
        expected_flags=custom ? UI_IGNORECOLOR : 0;
        expected_tint=(c & 128) && !custom ? (original & MakeColor(0, 0, 0, 255)) | (U32_WHITE & ~MakeColor(0, 0, 0, 255)) : original;
        int old_native=native_draws, old_legacy=legacy_draws;
        assert(IFaceFont_DrawQuakeString(23,10,expected_flags,1,text,1)==31);
        assert(tint==original);
        bool letter=(c & 127)>=32 && (c & 127)<127;
        assert(native_draws-old_native==letter && legacy_draws-old_legacy==!letter);
        assert(IFaceFont_DrawQuakeString(23,10,expected_flags,0,text,1)==23);
    }
    assert(IFaceFont_DrawQuakeString(23,10,0,5,NULL,1)==23);
    assert(IFaceFont_DrawQuakeString(23,10,0,5,"",1)==23);
    mode.integer=0;
    assert(IFaceFont_DrawQuakeString(23,10,expected_flags,2,"ABCD",1)==39 && string_draws==1);
    puts("PASS: all 255 raw bytes, stock/themed high-bit color/alpha, original symbols, cell bounds and classic fallback.");
    return 0;
}
