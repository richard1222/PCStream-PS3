/*
 * StreamPS3 client - hand-built SPRX import stubs for the
 * two libvdec Ex entry points (session 11). See vdecex.h
 * for why these exist and how the FNIDs were verified.
 *
 * This TU is pure assembly emitted through top-level __asm__
 * blocks so the stock Makefile %.c rule builds it. The stub
 * structure is cloned 1:1 from libvdec.a's own sprx.o (the
 * classic API's stub object), verified section-by-section
 * and relocation-by-relocation against it:
 *
 *   .sceStub.text          64-byte stubs, byte-identical to
 *                          the classic template (prologue,
 *                          lis/lwz of the FStub entry, load
 *                          fn ptr + TOC, bctrl, restore r2)
 *   .rodata.sceFNID        the two Ex FNIDs, in stub order
 *   .rodata.sceResident    "\0\0\0\0libvdec\0", verbatim
 *   .opd                   one descriptor per function
 *                          (ADDR64 -> stub text, R_PPC64_TOC)
 *   .data.sceFStub.libvdec one 32-bit stub pointer per fn
 *   .lib.stub              the 44-byte header, verbatim,
 *                          with its 3 address relocations
 *                          (resident name, FNID table, FStub)
 *
 * The only deliberate difference from sprx.o: the FNID
 * table's base symbol is named libvdec_ex (sprx.o's is
 * libvdec) so the two objects can coexist in one link
 * without a duplicate-symbol clash; the loader reads the
 * address from the .lib.stub entry, never the symbol name.
 * The library is identified by the resident NAME string,
 * which is "libvdec" exactly as in sprx.o.
 */

/* --- .sceStub.text: the two 64-byte stubs ------------------ */
__asm__(
    ".section .sceStub.text, \"ax\"\n"
    ".globl __vdecOpenEx\n"
    ".type __vdecOpenEx, @function\n"
    "__vdecOpenEx:\n"
    "mflr %r0\n"
    "std %r0, 16(%r1)\n"
    "std %r2, 40(%r1)\n"
    "stdu %r1, -128(%r1)\n"
    "lis %r12, vdecOpenEx_stub@ha\n"
    "lwz %r12, vdecOpenEx_stub@l(%r12)\n"
    "lwz %r0, 0(%r12)\n"
    "lwz %r2, 4(%r12)\n"
    "mtctr %r0\n"
    "bctrl\n"
    "addi %r1, %r1, 128\n"
    "ld %r2, 40(%r1)\n"
    "ld %r0, 16(%r1)\n"
    "mtlr %r0\n"
    "blr\n"
    "nop\n"
    ".globl __vdecQueryAttrEx\n"
    ".type __vdecQueryAttrEx, @function\n"
    "__vdecQueryAttrEx:\n"
    "mflr %r0\n"
    "std %r0, 16(%r1)\n"
    "std %r2, 40(%r1)\n"
    "stdu %r1, -128(%r1)\n"
    "lis %r12, vdecQueryAttrEx_stub@ha\n"
    "lwz %r12, vdecQueryAttrEx_stub@l(%r12)\n"
    "lwz %r0, 0(%r12)\n"
    "lwz %r2, 4(%r12)\n"
    "mtctr %r0\n"
    "bctrl\n"
    "addi %r1, %r1, 128\n"
    "ld %r2, 40(%r1)\n"
    "ld %r0, 16(%r1)\n"
    "mtlr %r0\n"
    "blr\n"
    "nop\n"
);

/* --- .opd: function descriptors ---------------------------- */
__asm__(
    ".section .opd, \"aw\"\n"
    ".globl vdecOpenEx\n"
    ".type vdecOpenEx, @function\n"
    "vdecOpenEx:\n"
    ".quad __vdecOpenEx\n"
    ".quad .TOC.@tocbase\n"
    ".quad 0\n"
    ".globl vdecQueryAttrEx\n"
    ".type vdecQueryAttrEx, @function\n"
    "vdecQueryAttrEx:\n"
    ".quad __vdecQueryAttrEx\n"
    ".quad .TOC.@tocbase\n"
    ".quad 0\n"
);

/* --- .data.sceFStub.libvdec: loader-patched stub ptrs ------ */
__asm__(
    ".section .data.sceFStub.libvdec, \"aw\"\n"
    ".globl vdecOpenEx_stub\n"
    "vdecOpenEx_stub:\n"
    ".long __vdecOpenEx\n"
    ".globl vdecQueryAttrEx_stub\n"
    "vdecQueryAttrEx_stub:\n"
    ".long __vdecQueryAttrEx\n"
);

/* --- .rodata.sceFNID: the Ex FNIDs, stub order ------------- */
__asm__(
    ".section .rodata.sceFNID, \"a\"\n"
    ".globl libvdec_ex\n"
    "libvdec_ex:\n"
    ".globl vdecOpenEx_fnid\n"
    "vdecOpenEx_fnid:\n"
    ".long 0x0053e2d8\n"   /* cellVdecOpenEx */
    ".globl vdecQueryAttrEx_fnid\n"
    "vdecQueryAttrEx_fnid:\n"
    ".long 0xc982a84a\n"   /* cellVdecQueryAttrEx */
);

/* --- .rodata.sceResident: library name block, verbatim ----- */
__asm__(
    ".section .rodata.sceResident, \"a\"\n"
    ".Lvdcex_version:\n"
    ".byte 0, 0, 0, 0\n"
    ".Lvdcex_name:\n"
    ".asciz \"libvdec\"\n"
);

/* --- .lib.stub: the 44-byte import header, verbatim -------- */
__asm__(
    ".section .lib.stub, \"aw\"\n"
    ".Lvdcex_header:\n"
    ".long 0x2c000001\n"
    ".long 0x00090000\n"
    ".long 0\n"
    ".long 0\n"
    ".long .Lvdcex_name\n"
    ".long libvdec_ex\n"
    ".long vdecOpenEx_stub\n"
    ".long 0\n"
    ".long 0\n"
    ".long 0\n"
    ".long 0\n"
);
