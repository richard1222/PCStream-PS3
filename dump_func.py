#!/usr/bin/env python3
import re
import subprocess
import sys

OBJDUMP = "/opt/ps3sdk/ppu/bin/ppu-objdump"


def dump(path, fname):
    txt = subprocess.run([OBJDUMP, "-d", path], capture_output=True,
                         text=True).stdout
    m = re.search(r"^[0-9a-f]+ <\.?" + re.escape(fname) + r">:\n(.*?)(?=\n[0-9a-f]+ <|\Z)",
                  txt, re.M | re.S)
    if not m:
        print(f"  ({fname} not found in {path})")
        return
    for ln in m.group(1).splitlines():
        mm = re.match(r"\s*[0-9a-f]+:\s+(?:[0-9a-f]{2} ?){4}\s*(.*)", ln)
        if mm:
            print("   ", re.sub(r"\s+", " ", mm.group(1).strip()))


if __name__ == "__main__":
    path, fname = sys.argv[1], sys.argv[2]
    print(f"--- {fname} in {path} ---")
    dump(path, fname)
