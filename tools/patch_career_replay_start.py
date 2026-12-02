#!/usr/bin/env python3
"""Prioritize PAD_ID_START before replay callbacks can consume it in career handlers."""
from pathlib import Path
import glob
import sys

CALL = "sub_8285D890(ctx, base);"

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

def patch_function(address, injections, return_label):
    path, text, start, end, block = load_function(address)
    markers = [line.strip() for injection in injections for line in injection.splitlines()
               if "CAREER_REPLAY_START_TYPE" in line]
    if all(marker in block for marker in markers):
        print(f"career replay patch: already present in sub_{address}")
        return
    if any(marker in block for marker in markers):
        sys.exit(f"career replay patch: partial patch detected in sub_{address}; refusing to duplicate")
    count = block.count(CALL)
    if count != len(injections):
        sys.exit(f"career replay patch: sub_{address} expected {len(injections)} callback dispatches, found {count}")
    if return_label not in block:
        sys.exit(f"career replay patch: handled-return label {return_label} missing in sub_{address}")
    pieces = block.split(CALL)
    rebuilt = pieces[0]
    for i, injection in enumerate(injections):
        rebuilt += injection + "\n\t" + CALL + pieces[i + 1]
    text = text[:start] + rebuilt + text[end:]
    path.write_text(text, encoding="utf-8")
    print(f"career replay patch: patched sub_{address} in {path}")

type8_first = """\n\t// CAREER_REPLAY_START_TYPE8_STATE5_PATCH_A: prioritize START before the state-5 replay callback.
\tif (PPC_LOAD_U32(ctx.r30.u32 + 28) == 5) {
\t\tctx.lr = 0x82880378;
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

type8_second = """\n\t// CAREER_REPLAY_START_TYPE8_STATE5_PATCH_B: prioritize START before the state-5 replay callback.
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
type8_second = """\n\t// CAREER_REPLAY_START_TYPE8_STATE5_PATCH_B: prioritize START before the state-5 replay callback.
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

type8_second = """\n\t// CAREER_REPLAY_START_TYPE8_STATE5_PATCH_B: prioritize START before the state-5 replay callback.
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

patch_function("828801B0", [type8_first, type8_second], "loc_828802A4:")
patch_function("8287F7C0", [type9_first, type9_second], "loc_8287F994:")
