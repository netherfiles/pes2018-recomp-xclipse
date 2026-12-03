#!/usr/bin/env python3
"""Prioritize the START callback in state 5 of career replay callback dispatch."""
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
               if "CAREER_REPLAY_START_ORDER" in line]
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
    print(f"career replay patch: prioritized state-5 START order in sub_{address}")

def swap_callbacks(state_ptr, label, start_addr, other_addr):
    # EXPERIMENT: force START callback priority in every dispatcher state,
    # not only state 5. Isolated test branch; may affect non-replay menus/gameplay.
    return f"""\n\t// CAREER_REPLAY_START_FORCE_ALL_STATES_{label}: put START in priority slot r7.
\tctx.r6.u32 = 0x{other_addr};
\tctx.r7.u32 = 0x{start_addr};
"""

# Type 8 handler: both callback tables use r6=START (8287A8F0), r7=replay handler (8287A5F8).
type8_a = swap_callbacks("ctx.r30", "TYPE8_A", "8287A8F0", "8287A5F8")
type8_b = swap_callbacks("ctx.r30", "TYPE8_B", "8287A8F0", "8287A5F8")

# Type 9 handler: first table is the same pair; second uses 82876050 as START callback.
type9_a = swap_callbacks("ctx.r29", "TYPE9_A", "8287A8F0", "8287A5F8")
type9_b = swap_callbacks("ctx.r29", "TYPE9_B", "82876050", "8287D8B0")

patch_function("828801B0", [type8_a, type8_b], "loc_828802A4:")
patch_function("8287F7C0", [type9_a, type9_b], "loc_8287F994:")
