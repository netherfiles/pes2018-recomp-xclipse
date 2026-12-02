#!/usr/bin/env python3
"""Prioritize PAD_ID_START in the type-8 career replay callback state."""
from pathlib import Path
import glob
import sys

MARKER = "PPC_FUNC_IMPL(__imp__sub_828801B0) {"
CALL = "sub_8285D890(ctx, base);"
PATCH_TAG = "CAREER_REPLAY_START_TYPE8_STATE5_PATCH"
INJECTION = """\n\t// CAREER_REPLAY_START_TYPE8_STATE5_PATCH: test START before the state-5 callback can consume the input.
\tif (PPC_LOAD_U32(ctx.r30.u32 + 28) == 5) {
\t\tctx.lr = 0x828805A8;
\t\tctx.r3.u32 = ctx.r31.u32;
\t\tctx.r4.u32 = ctx.r30.u32;
\t\tsub_8287A8F0(ctx, base);
\t\tif (ctx.r3.u32 != 0) goto loc_828802A4;
\t\tctx.r3.u32 = ctx.r31.u32;
\t\tctx.r4.u32 = ctx.r30.u32;
\t\tctx.r5.u32 = 0x8287A2B8;
\t\tctx.r6.u32 = 0x8287A8F0;
\t\tctx.r7.u32 = 0x8287A5F8;
\t}
"""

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
    end = text.find("PPC_FUNC_IMPL(", start + len(MARKER))
    if end < 0:
        end = len(text)
    block = text[start:end]
    if PATCH_TAG in block:
        matches.append((path, text, True))
        continue
    if block.count(CALL) != 1:
        sys.exit(f"career replay patch: expected exactly one {CALL!r} in {name}, found {block.count(CALL)}")
    if "loc_828802A4:" not in block:
        sys.exit(f"career replay patch: handled-return label missing in {name}")
    matches.append((path, text, False))

if len(matches) != 1:
    sys.exit(f"career replay patch: expected exactly one type-8 handler, found {len(matches)}")

path, text, already = matches[0]
if already:
    print(f"career replay patch: already applied in {path}")
else:
    start = text.find(MARKER)
    end = text.find("PPC_FUNC_IMPL(", start + len(MARKER))
    if end < 0:
        end = len(text)
    block = text[start:end]
    block = block.replace(CALL, INJECTION + "\n\t" + CALL, 1)
    text = text[:start] + block + text[end:]
    path.write_text(text, encoding="utf-8")
    print(f"career replay patch: prioritized type-8 state-5 START callback in {path}")
