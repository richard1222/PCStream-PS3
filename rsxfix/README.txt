commands_repaired.o - provenance (PCStream-PS3 session 12)
============================================================

What this file is
-----------------
A drop-in replacement for the commands.o member of PSL1GHT's
librsx.a, linked into the PCStream-PS3 client ahead of the
archive (see the OBJECTS line in ../Makefile). Its symbol
table is identical to the stock object's, so the linker
takes every rsx* command-emitter definition from this file
and never pulls the stock member.

The defect it repairs
---------------------
librsx's command emitters check whether the next emission
fits before the end of the command buffer; when it does
not, they invoke the context callback through the
rsxContextCallback asm trampoline, which repositions the
production pointer. The stock trampoline's clobber list is
"r31", "r0", "lr" - it omits "memory", so the compiler is
entitled to assume the callback does not change memory and
may keep using a production pointer cached before the
call. An emission that straddles the buffer wrap can then
be split: its head written through the stale pointer, the
rest through the new one. On hardware this presented as a
wedge at the first full wrap of the 2 MB command buffer -
presented frame 2820 in both session 8 and session 11 of
this client (see ../M1-SESSION12.md).

The repair adds the "memory" clobber to the trampoline, so
every emitter reloads the production pointer after the
callback. It is a compiler-contract fix, not a GPU fence or
scheduling change.

Where it came from
------------------
Rebuilt for the PPSSPP PS3 / Manhunt 2 project from the
official PSL1GHT source, pinned at commit
dd4e8c9be744e3273d665c393fa6d97a87402e2e (the callback
header of that commit matches the installed SDK exactly).
Full evidence lives in that project's repair folder:
  Documents\Codex\2026-11-12\le\work\psp-ps3-manhunt-001\
      rsx-callback-repair\
  STATUS.md, check_callback.py,
  callback-regression-results.json (installed/baseline
  objects fail the wrap case; the patched object passes
  both cases), baseline.o, patched.o, link-receipt.json.

Verification before reuse here (session 12)
-------------------------------------------
- Installed SDK archive /opt/ps3sdk/ppu/lib/librsx.a
  SHA-256 6e1808ffd339b88ec68163d2055ad168db015f48dc3122772d276773722af3bb
  - identical to the repair project's recorded baseline
  (link-receipt.json: sdk_archive_sha256).
- This file is byte-identical to that project's patched.o:
  157,672 bytes, SHA-256
  9f23148a1045560f49ef1701bbb454cb70a7234c37cb07156e6e4be1d19ca38b.
- The repair project's baseline.o is byte-identical to the
  commands.o member of the installed SDK archive, and this
  object's symbol table matches both - a true drop-in.
- After linking, the client's ELF is disassembly-checked
  to confirm the repaired emitters are the ones in the
  binary (M1-SESSION12.md records the check).

Private - do not publish. This object and the know-how
above stay inside Rich's projects.
