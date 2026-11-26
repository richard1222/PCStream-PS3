#include "ui.h"
#include <ft2build.h>
#include FT_FREETYPE_H
#include <stdlib.h>
#include <string.h>

typedef struct { SDL_Surface *bitmap; int left, top, advance; } Glyph;
static FT_Library library;
static FT_Face face;
static const int sizes[4] = {18, 26, 42, 96};
static Glyph glyphs[4][96];

static int level_for(int pixels) {
    if (pixels >= 72) return 3;
    if (pixels >= 36) return 2;
    if (pixels >= 23) return 1;
    return 0;
}

int ui_font_open(const char *path) {
    if (FT_Init_FreeType(&library)) return -1;
    if (FT_New_Face(library, path, 0, &face)) { FT_Done_FreeType(library); library = 0; return -1; }
    return 0;
}

void ui_font_close(void) {
    int i, j;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 96; j++)
            if (glyphs[i][j].bitmap) SDL_FreeSurface(glyphs[i][j].bitmap);
    if (face) FT_Done_Face(face);
    if (library) FT_Done_FreeType(library);
    face = 0; library = 0;
    memset(glyphs, 0, sizeof(glyphs));
}

void ui_rect(SDL_Surface *s, int x, int y, int w, int h, Uint32 rgb) {
    SDL_Rect r = { x * s->w / 1280, y * s->h / 720, w * s->w / 1280, h * s->h / 720 };
    SDL_FillRect(s, &r, SDL_MapRGB(s->format, (rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255));
}

static Glyph *glyph_for(SDL_Surface *s, int level, unsigned char c) {
    Glyph *g = &glyphs[level][c - 32];
    int xx, yy;
    if (!g->bitmap) {
        FT_GlyphSlot slot;
        FT_Set_Pixel_Sizes(face, 0, sizes[level] * s->h / 720);
        if (FT_Load_Char(face, c, FT_LOAD_RENDER)) return NULL;
        slot = face->glyph;
        g->left = slot->bitmap_left;
        g->top = slot->bitmap_top;
        g->advance = slot->advance.x >> 6;
        g->bitmap = SDL_CreateRGBSurfaceWithFormat(0,
                        slot->bitmap.width ? (int)slot->bitmap.width : 1,
                        slot->bitmap.rows ? (int)slot->bitmap.rows : 1,
                        32, SDL_PIXELFORMAT_ARGB8888);
        if (!g->bitmap) return NULL;
        SDL_FillRect(g->bitmap, 0, 0);
        for (yy = 0; yy < (int)slot->bitmap.rows; yy++)
            for (xx = 0; xx < (int)slot->bitmap.width; xx++)
                ((Uint32 *)((Uint8 *)g->bitmap->pixels + yy * g->bitmap->pitch))[xx] =
                    ((Uint32)slot->bitmap.buffer[yy * slot->bitmap.pitch + xx] << 24) | 0xffffff;
        SDL_SetSurfaceBlendMode(g->bitmap, SDL_BLENDMODE_BLEND);
    }
    return g;
}

void ui_text(SDL_Surface *s, int x, int y, int pixels, Uint32 rgb, const char *str) {
    int level = level_for(pixels), sx = x * s->w / 1280, sy = y * s->h / 720;
    if (!face) return;
    while (*str && sx < s->w - 12) {
        unsigned char c = (unsigned char)*str++;
        Glyph *g;
        SDL_Rect dst;
        if (c < 32 || c > 126) c = '?';
        g = glyph_for(s, level, c);
        if (!g) continue;
        SDL_SetSurfaceColorMod(g->bitmap, (rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255);
        dst.x = sx + g->left;
        dst.y = sy + sizes[level] * s->h / 720 - g->top;
        dst.w = 0; dst.h = 0;
        SDL_BlitSurface(g->bitmap, 0, s, &dst);
        sx += g->advance;
    }
}

int ui_text_width(int pixels, const char *str) {
    int level = level_for(pixels), w = 0;
    if (!face) return 0;
    FT_Set_Pixel_Sizes(face, 0, sizes[level]);
    while (*str) {
        unsigned char c = (unsigned char)*str++;
        if (c < 32 || c > 126) c = '?';
        if (FT_Load_Char(face, c, FT_LOAD_DEFAULT) == 0)
            w += (int)(face->glyph->advance.x >> 6);
    }
    return w;
}
