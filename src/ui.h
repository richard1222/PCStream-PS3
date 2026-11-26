#ifndef UI_H
#define UI_H
#include <SDL.h>
/* Tiny FreeType text renderer over an SDL software surface, following
 * the Neon Lounge ui.c pattern (glyph cache, 1280x720 logical grid). */
int  ui_font_open(const char *path);
void ui_font_close(void);
void ui_rect(SDL_Surface *s, int x, int y, int w, int h, Uint32 rgb);
void ui_text(SDL_Surface *s, int x, int y, int pixels, Uint32 rgb, const char *str);
int  ui_text_width(int pixels, const char *str);
#endif
