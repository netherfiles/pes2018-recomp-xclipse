#!/usr/bin/env python3
"""Add bounded runtime traces to the START replay callback/dispatch path."""
from pathlib import Path
import glob
import sys

TARGETS = {
    "8287A8F0": ("callback", None),
    "82876050": ("callback", None),
    "828801B0": ("dispatcher", "r30"),
    "8287F7C0": ("dispatcher", "r29"),
    "8285D890": ("evaluator", None),
}
INCLUDE = '#include "../runtime/log.h"'
MARK = "START_RUNTIME_TRACE_"

def injection(address):
    kind, state_reg = TARGETS[address]
    prefix = f"start_trace_{address.lower()}"
    if kind == "callback":
        body = (
            f"\n\t// {MARK}{address}: bounded diagnostic only; no guest state is changed.\n"
            f"\tstatic std::atomic<uint32_t> {prefix}_seq{{0}};\n"
            f"\tconst uint32_t {prefix}_n = {prefix}_seq.fetch_add(1, std::memory_order_relaxed);\n"
            f"\tif ({prefix}_n < 128) LOGI(\"[STARTTRACE] callback=sub_{address} n=%u ctx=%08X gate105=%u r4=%08X r5=%08X r6=%08X r7=%08X\", "
            f"{prefix}_n, ctx.r3.u32, ctx.r3.u32 ? unsigned(PPC_LOAD_U8(ctx.r3.u32 + 261)) : 255u, "
            f"ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32);\n"
        )
    elif kind == "dispatcher":
        body = (
            f"\n\t// {MARK}{address}: bounded state/callback dispatch trace; read-only.\n"
            f"\tstatic std::atomic<uint32_t> {prefix}_seq{{0}};\n"
            f"\tconst uint32_t {prefix}_n = {prefix}_seq.fetch_add(1, std::memory_order_relaxed);\n"
            f"\tif ({prefix}_n < 128) LOGI(\"[STARTTRACE] dispatcher=sub_{address} n=%u state=%u state_ptr=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X\", "
            f"{prefix}_n, ctx.{state_reg}.u32 ? unsigned(PPC_LOAD_U32(ctx.{state_reg}.u32 + 28)) : 0xFFFFFFFFu, "
            f"ctx.{state_reg}.u32, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32);\n"
        )
    else:
        body = (
            f"\n\t// {MARK}{address}: bounded command-evaluator register trace; read-only.\n"
            f"\tstatic std::atomic<uint32_t> {prefix}_seq{{0}};\n"
            f"\tconst uint32_t {prefix}_n = {prefix}_seq.fetch_add(1, std::memory_order_relaxed);\n"
            f"\tif ({prefix}_n < 128) LOGI(\"[STARTTRACE] evaluator=sub_{address} n=%u r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X\", "
            f"{prefix}_n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32, ctx.r9.u32, ctx.r10.u32);\n"
        )
    return body

def instrument_block(source, address):
    marker = f"PPC_FUNC_IMPL(__imp__sub_{address}) {{"
    if source.count(marker) != 1:
        raise ValueError(f"sub_{address}: expected one function marker, got {source.count(marker)}")
    start = source.index(marker)
    end = source.find("PPC_FUNC_IMPL(", start + len(marker))
    if end < 0:
        end = len(source)
    block = source[start:end]
    tag = f"{MARK}{address}"
    if tag in block:
        return source, False
    block = block.replace(marker, marker + injection(address), 1)
    return source[:start] + block + source[end:], True

def self_test():
    sample = "\n".join(f"PPC_FUNC_IMPL(__imp__sub_{a}) {{\n  return;\n}}" for a in TARGETS)
    for address in TARGETS:
        sample, changed = instrument_block(sample, address)
        assert changed, f"self-test: sub_{address} was not instrumented"
    for address in TARGETS:
        sample, changed = instrument_block(sample, address)
        assert not changed, f"self-test: sub_{address} is not idempotent"
        assert sample.count(f"{MARK}{address}") == 1
    assert sample.count("LOGI(\"[STARTTRACE]") == len(TARGETS)
    print("START runtime trace self-test: PASS (5 targets, bounded logs, idempotence)")
    
def main():
    if sys.argv[1:] == ["--self-test"]:
        self_test()
        return
    if sys.argv[1:]:
        raise SystemExit("usage: patch_start_runtime_trace.py [--self-test]")
    files = sorted(glob.glob("ppc/ppc_recomp.*.cpp"))
    if not files:
        raise SystemExit("START runtime trace: generated ppc sources not found")
    for address in TARGETS:
        found = []
        for filename in files:
            source = Path(filename).read_text(encoding="utf-8")
            if f"PPC_FUNC_IMPL(__imp__sub_{address}) {{" in source:
                found.append((Path(filename), source))
        if len(found) != 1:
            raise SystemExit(f"START runtime trace: sub_{address} found in {len(found)} files; expected one")
        path, source = found[0]
        patched, changed = instrument_block(source, address)
        if changed:
            if INCLUDE not in patched:
                patched = INCLUDE + "\n" + patched
            path.write_text(patched, encoding="utf-8")
            print(f"START runtime trace: instrumented sub_{address} in {path}")
        else:
            print(f"START runtime trace: sub_{address} already instrumented")
    print("START runtime trace: bounded to 128 entries per target; guest memory is read-only")

if __name__ == "__main__":
    main()
