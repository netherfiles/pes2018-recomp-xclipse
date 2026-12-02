#!/usr/bin/env python3
"""Prioritize PAD_ID_START before replay callbacks can consume it in career handlers."""
from pathlib import Path
import glob
import sys

def load_function(address):
    marker = f"PPC_FUNC_IMPL(__imp__sub_{address}) {{"
    for name in sorted(glob.glob("ppc/ppc_recomp.*.cpp")):
        path = Path(name)
        text = path.read_text(encoding="utf-8")
        start = text.find(marker)
        if start < 0:
            continue
        end = text.find("PPC_FUNC_IMPL(", start + len(marker))
        if end < 0:
            end = len(text)
        return path, text, start, end, text[start:end]
    sys.exit(f"career replay patch: function sub_{address} not found")

def patch_call(address, call_index, expected_calls, tag, injection):
    path, text, start, end, block = load_function(address)
    if tag in block:
        return path, text, True
    call = "sub_8285D890(ctx, base);"
    count = block.count(call)
    if count != expected_calls:
        sys.exit(f"career replay patch: sub_{address} expected {expected_calls} callback dispatches, found {count}")
    if address == "828801B0" and "loc_828802A4:" not in block:
        sys.exit("career replay patch: type-8 handled-return label missing")
    if address == "8287F7C0" and "loc_8287F994:" not in block:
        sys.exit("career replay patch: type-9 handled-return label missing")
    pieces = block.split(call)
    block = pieces[0]
    for i in range(expected_calls):
        block += (injection[i] if i == call_index else "")
        block += call
        block += pieces[i + 1] if i + 1 < len(pieces) else ""
    text = text[:start] + block + text[end:]
    path.write_text(text, encoding="utf-8")
    return path, text, False

type8 = """\n\t// CAREER_REPLAY_START_TYPE8_STATE5_PATCH: prioritize START over the state-5 replay callback.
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

type9_first = """\n\t// CAREER_REPLAY_START_TYPE9_STATE5_PATCH_A: prioritize START over the state-5 replay callback.
\tif (PPC_LOAD_U32(ctx.r29.u32 + 28) == 5) {
\t\tctx.lr = 0x8287F8CC;
\t\tctx.r3.u32 = ctx.r31.u32;
\t\tctx.r4.u32 = ctx.r29.u32;
\t\tsub_8287A8F0(ctx, base);
\t\tif (ctx.r3.u32 != 0) goto loc_8287F994;
\t\tctx.r3.u32 = ctx.r31.u32;
\t\tctx.r4.u32 = ctx.r29.u32;
\t\tctx.r5.u32 = 0x8287A2B8;
\t\tctx.r6.u32 = 0x8287A8F0;
\t\tctx.r7.u32 = 0x8287A5F8;
\t}
"""

type9_second = """\n\t// CAREER_REPLAY_START_TYPE9_STATE5_PATCH_B: prioritize START over the state-5 replay callback.
\tif (PPC_LOAD_U32(ctx.r29.u32 + 28) == 5) {
\t\tctx.lr = 0x8288017C;
\t\tctx.r3.u32 = ctx.r31.u32;
\t\tctx.r4.u32 = ctx.r29.u32;
\t\tsub_82876050(ctx, base);
\t\tif (ctx.r3.u32 != 0) goto loc_8287F994;
\t\tctx.r3.u32 = ctx.r31.u32;
\t\tctx.r4.u32 = ctx.r29.u32;
\t\tctx.r5.u32 = 0x82875960;
\t\tctx.r6.u32 = 0x82876050;
\t\tctx.r7.u32 = 0x8287D8B0;
\t}
"""

# Type 8 has one callback dispatcher; type 9 has two distinct callback tables.
for address, expected, injections in (
    ("828801B0", 1, [type8]),
    ("8287F7C0", 2, [type9_first, type9_second]),
):
    path, _, already = patch_call(address, 0, expected, "CAREER_REPLAY_START_TYPE", injections)
    print(f"career replay patch: {'already present' if already else 'patched'} sub_{address} in {path}")
