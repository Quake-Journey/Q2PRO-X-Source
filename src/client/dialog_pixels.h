#pragma once
#include "menu_colors.h"
#include "interface_font.h"

/* Pixel-coordinate overlays use their own DPI/font base. Dialog settings are
 * multipliers on that base; no mutation of the editor's metrics or hit state. */
static inline int MenuDialog_PixelRow(int base_row, int base_height)
{
    float scale = max(MenuColors_DialogSize(MENU_DIALOG_TITLE),
                      max(MenuColors_DialogSize(MENU_DIALOG_TEXT),
                          MenuColors_DialogSize(MENU_DIALOG_BUTTON)));
    return max(1, (int)ceilf(base_height * scale) + max(4, base_row - base_height));
}
static inline int MenuDialog_PixelCell(int base, menu_dialog_size_t size)
{ return max(1, (int)ceilf(base * MenuColors_DialogSize(size))); }

static inline size_t MenuDialog_PixelBytes(const char *s, int cells)
{
    const char *p=s; int n=0;
    while (*p) {
        if (((byte)*p & 0xc0) != 0x80 && n++ == cells) break;
        p++;
    }
    return p-s;
}
static inline int MenuDialog_PixelGlyphs(const char *s)
{ int n=0; for (; *s; s++) if (((byte)*s & 0xc0) != 0x80) n++; return n; }

static inline void MenuDialog_PixelText(int x,int y,int width,int cw,int ch,
    menu_dialog_size_t size,menu_color_role_t color,uint32_t fallback,
    const char *text,qhandle_t font)
{
    if(width<=0 || !text)return;
    cw=MenuDialog_PixelCell(cw,size); ch=MenuDialog_PixelCell(ch,size);
    /* Headings/buttons fit as a whole; input and body text clip on glyph edges. */
    int measured=MenuDialog_PixelGlyphs(text)*cw;
    if(size!=MENU_DIALOG_TEXT && measured>width) {
        float fit=width/(float)measured;
        cw=max(1,(int)(cw*fit));ch=max(1,(int)(ch*fit));
    }
    size_t bytes=MenuDialog_PixelBytes(text,width/cw);
    R_SetColor(MenuColors_Get(color,fallback));
    IFaceFont_DrawStringSized(x,y,0,bytes,text,cw,ch,font);
    R_ClearColor();
}

/* Identical wrap for measurement and drawing, bounded UTF-8 lines. */
static inline int MenuDialog_PixelWrap(int x,int y,int width,int cw,int ch,
    int row,int max_rows,const char *text,qhandle_t font,bool draw)
{
    int cells=max(1,width/MenuDialog_PixelCell(cw,MENU_DIALOG_TEXT));
    int rows=0; const char *p=text;
    while(*p && rows<max_rows) {
        while(*p==' ')p++;
        if(!*p)break;
        size_t count=MenuDialog_PixelBytes(p,cells), split=count;
        if(p[count]) {
            while(split && p[split]!=' ')split--;
            if(!split)split=count;
        }
        char line[1024];split=min(split,sizeof(line)-1);
        memcpy(line,p,split);line[split]=0;
        if(draw)MenuDialog_PixelText(x,y+rows*row,width,cw,ch,MENU_DIALOG_TEXT,
            MENU_COLOR_DIALOG_TEXT,COLOR_WHITE,line,font);
        p+=split; rows++;
    }
    return rows;
}
