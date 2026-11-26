/* Symbols for the bin2s-embedded compiled fragment program
 * (src/shaders/fullscreen.fcg -> cgcomp -f -> bin2s). The
 * array IS an rsxFragmentProgram image. */
#ifndef FULLSCREEN_FPO_H
#define FULLSCREEN_FPO_H

#include <ppu-types.h>

extern const u8  fullscreen_fpo[];
extern const u8  fullscreen_fpo_end[];
extern const u32 fullscreen_fpo_size;

#endif
