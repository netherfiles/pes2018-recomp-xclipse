#!/usr/bin/env python3
"""Experimental START test: ignore the +0x105 gate only inside the two START callbacks.

This does not write to guest memory. It replaces the callback's read of the
context flag with zero in generated C++, leaving the original structure intact.
The build must fail closed if the expected single read is not found.
"""
from pathlib import Path
import glob
import re
import sys

TARGETS = ("8287A8F0", "82876050")
READ = re.compile(
    r"PPC_LOAD_U8\\s*\\(\\s*ctx\\.r3\\.u32\\s*\\+\\s*(?:0x0*105|261)\\s*\\)",
    re.IGNORECASE,
)

def locate(address):
    marker = f"PPC_FUNC_IMPL(__imp__sub_{address}) {{"
    for filename in sorted(glob.glob("ppc/ppc_recomp.*.cpp")):
        path = Path(filename)
        source = path.read_text(encoding="utf-8")
        start = source.find(marker)
        if start < 0:
            continue
        end = source.find("PPC_FUNC_IMPL(", start + len(marker))
        if end < 0:
            end = len(source)
        return path, source, start, end
    sys.exit(f"START flag test: sub_{address} not found in generated PPC sources")

for address in TARGETS:
    path, source, start, end = locate(address)
    block = source[start:end]
    count = len(READ.findall(block))
    if count != 1:
        sys.exit(
            f"START flag test: expected exactly one +0x105 byte read in "
            f"sub_{address}, found {count}; refusing unsafe patch"
        )
    patched = READ.sub("0u", block, count=1)
    source = source[:start] + patched + source[end:]
    path.write_text(source, encoding="utf-8")
    print(f"START flag test: sub_{address} ignores +0x105 read (guest memory unchanged)")
