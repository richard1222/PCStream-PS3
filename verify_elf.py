#!/usr/bin/env python3
"""Session 12 post-link check: confirm the built client ELF carries the
REPAIRED librsx command emitters (from rsxfix/commands_repaired.o), not
the stock archive member. Compares normalized instruction streams of
key emitter functions between the ELF and the repaired object, and
also against the stock archive member extracted from librsx.a."""
import re
import subprocess
import sys

OBJDUMP = "/opt/ps3sdk/ppu/bin/ppu-objdump"
ELF = "streamps3_client.elf"
PATCHED = "rsxfix/commands_repaired.o"
LIBRSX = "/opt/ps3sdk/ppu/lib/librsx.a"
FUNCS = ["rsxSetReturnCommand", "rsxLoadVertexProgramBlock",
         "rsxSetJumpCommand", "rsxLoadFragmentProgramLocation"]


def disasm(path):
    r = subprocess.run([OBJDUMP, "-d", path], capture_output=True,
                       text=True)
    return r.stdout


def extract(txt, fname):
    # Labels appear as <name> in the ELF and <.name> in the .o.
    m = re.search(r"^[0-9a-f]+ <\.?" + re.escape(fname) + r">:\n(.*?)(?=\n[0-9a-f]+ <|\Z)",
                  txt, re.M | re.S)
    if not m:
        return None
    lines = []
    for ln in m.group(1).splitlines():
        mm = re.match(r"\s*[0-9a-f]+:\s+(?:[0-9a-f]{2} ?){4}\s*(.*)", ln)
        if mm:
            lines.append(re.sub(r"\s+", " ", mm.group(1).strip()))
    return lines


def norm(lines):
    """Structural signature: mnemonic + register operands, with all
    numeric immediates, addresses and symbol refs removed. The
    stock-vs-repaired difference is structural (a production-pointer
    reload after the callback call), so this is the right signal -
    and it is immune to link-time address relocation."""
    out = []
    for l in lines:
        l = re.sub(r"<[^>]*>", "", l)          # symbol refs
        l = re.sub(r"0x[0-9a-f]+", "", l)      # hex immediates
        l = re.sub(r"\b\d+\b", "", l)          # decimal immediates
        l = re.sub(r"\(\s*\)", "()", l)
        l = re.sub(r"[,\s]+", " ", l).strip()
        out.append(l)
    return out


def main():
    elf_txt = disasm(ELF)
    pat_txt = disasm(PATCHED)
    # stock member for contrast
    subprocess.run(["/opt/ps3sdk/ppu/bin/ppu-ar", "x", LIBRSX,
                    "commands.o"], cwd="/tmp", capture_output=True)
    stock_txt = disasm("/tmp/commands.o")
    ok = True
    for fn in FUNCS:
        e = extract(elf_txt, fn)
        p = extract(pat_txt, fn)
        s = extract(stock_txt, fn)
        if e is None or p is None:
            print(f"{fn}: MISSING elf={e is not None} patched={p is not None}")
            ok = False
            continue
        ne, np_, ns = norm(e), norm(p), norm(s) if s else None
        match_p = (ne == np_)
        match_s = (ns is not None and ne == ns)
        print(f"{fn}: elf={len(ne)} insns, patched={len(np_)}, "
              f"stock={len(ns) if ns else '-'} | "
              f"ELF==patched: {match_p} | ELF==stock: {match_s}")
        if not match_p:
            ok = False
            for i in range(min(len(ne), len(np_))):
                if ne[i] != np_[i]:
                    print(f"   first ELF-vs-patched diff at insn {i}: "
                          f"elf '{ne[i]}' vs patched '{np_[i]}'")
                    break
    print("VERDICT:", "ELF CARRIES THE REPAIRED EMITTERS"
          if ok else "MISMATCH - DO NOT SHIP")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
