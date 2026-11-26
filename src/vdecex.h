/*
 * StreamPS3 client - cellVdec Ex entry points (session 11).
 *
 * PSL1GHT's libvdec exports only the classic API (vdecOpen,
 * vdecQueryAttr, ...). The Ex API - cellVdecOpenEx /
 * cellVdecQueryAttrEx in the official SDK - is what DeepPlay
 * uses to open the decoder in its low-delay mode: a
 * codec-specific info block rides along with the type, and
 * for H.264 it carries the two levers that matter here
 * (deblocking filter off, a small fixed decoded-frame-buffer
 * count) plus the no-reorder picture output the Ex path is
 * known for.
 *
 * The functions themselves are bound by the hand-built SPRX
 * stub in vdecex.c, cloned 1:1 from libvdec.a's own stub
 * object: same 64-byte stub code, same .lib.stub header, same
 * FNID/FStub/Resident sections - against the libvdec module
 * the app already loads. FNIDs (verified three ways: the
 * NID algorithm reproduces the classic functions' known
 * FNIDs, and both values appear literally in DeepPlay's
 * EBOOT import table):
 *   cellVdecOpenEx      = 0x0053e2d8
 *   cellVdecQueryAttrEx = 0xc982a84a
 *
 * Struct layouts follow the official SDK (cross-checked
 * against RPCS3's cellVdec.h on this machine). All fields
 * are big-endian on the wire; the PPU is big-endian, so
 * plain native fields are correct. Pointer fields inside
 * these structs are 32-bit guest addresses, exactly like
 * the classic API's vdecConfig.mem_addr.
 */
#ifndef VDECEX_H
#define VDECEX_H

#include <ppu-types.h>
#include <codec/vdec.h> /* vdecAttr, vdecClosure (layouts shared with Ex) */

/* CellVdecTypeEx: classic type + codec-specific info block. */
typedef struct {
    u32 codec_type;           /* VDEC_CODEC_TYPE_* */
    u32 profile_level;
    u32 codec_specific_info;  /* 32-bit addr of vdecAvcSpecificInfo etc. */
} vdecTypeEx;

/* CellVdecResourceEx: classic vdecConfig + SPURS resource
 * address (0 = unused; we run the decoder on raw SPUs). */
typedef struct {
    u32 mem_addr;
    u32 mem_size;
    s32 ppu_thread_prio;
    u32 ppu_thread_stack_size;
    s32 spu_thread_prio;
    u32 num_spus;
    u32 spurs_resource_addr;
} vdecResourceEx;

/* CellVdecAvcSpecificInfo (H.264 codec-specific block).
 * this_size must equal sizeof(vdecAvcSpecificInfo) = 12;
 * the library validates it. */
typedef struct {
    u32 this_size;
    u16 max_decoded_frame_width;
    u16 max_decoded_frame_height;
    u8  disable_deblocking_filter;
    u8  number_of_decoded_frame_buffer;
    u8  reserved[2];
} vdecAvcSpecificInfo;

/* CellVdecAttr is layout-identical to PSL1GHT's vdecAttr,
 * and CellVdecCb to vdecClosure, so the classic types are
 * reused for the Ex signatures. */
s32 vdecQueryAttrEx(const vdecTypeEx *type, vdecAttr *attr);
s32 vdecOpenEx(const vdecTypeEx *type, const vdecResourceEx *resource,
               const vdecClosure *closure, u32 *handleptr);

#endif
