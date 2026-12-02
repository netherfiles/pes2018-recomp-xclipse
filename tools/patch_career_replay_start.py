#!/usr/bin/env python3
"""Restore the guarded PAD_ID_START/skip handler for career replay type-8 objects."""
from pathlib import Path
import glob
import sys

MARKER = "PPC_FUNC_IMPL(__imp__sub_828801B0) {"
CALL = "sub_825E4960(ctx, base);"
PATCH_TAG = "CAREER_REPLAY_START_TYPE8_PATCH"
INJECTION = (
    "\n\t// CAREER_REPLAY_START_TYPE8_PATCH: type-8 career objects need the same guarded START path as type-9.\n"
    "\tctx.lr = 0x828801EC;\n"
    "\tctx.r3.u32 = ctx.r31.u32;\n"
    "\tctx.r4.u32 = ctx.r30.u32;\n"
    "\tsub_82876050(ctx, base);\n"
    "\tif (ctx.r3.u32 != 0) goto loc_828802A4;\n"
)

files = sorted(glob.glob("ppc/ppc_recomp.*.cpp"))
if not files:
    sys.exit("career replay patch: no generated ppc_recomp.*.cpp files found")

matches = []
for name in files:
    path = Path(name)
    text = path.read_text(encoding="utf-8")
    start = text.find(MARKER)
    if start < 0:
        continue
    end = text.find("PPC_WEAK_FUNC(sub_828801B0)", start)
    if end < 0:
        sys.exit(f"career replay patch: wrapper boundary missing in {name}")
    block = text[start:end]
    if PATCH_TAG in block:
        matches.append((path, text, True))
        continue
    if block.count(CALL) != 1:
        sys.exit(f"career replay patch: expected one {CALL!r} in {name}, found {block.count(CALL)}")
    if "loc_828802A4:" not in block:
        sys.exit(f"career replay patch: safe handled-return label missing in {name}")
    matches.append((path, text, False))

if len(matches) != 1:
    sys.exit(f"career replay patch: expected exactly one type-8 handler, found {len(matches)}")

path, text, already = matches[0]
if already:
    print(f"career replay patch: already applied in {path}")
else:
    start = text.find(MARKER)
    end = text.find("PPC_WEAK_FUNC(sub_828801B0)", start)
    block = text[start:end]
    block = block.replace(CALL, CALL + INJECTION, 1)
    text = text[:start] + block + text[end:]
    path.write_text(text, encoding="utf-8")
    print(f"career replay patch: applied to {path}")
