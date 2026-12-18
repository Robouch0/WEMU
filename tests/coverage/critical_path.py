#!/usr/bin/env python3
"""Summarise an lcov tracefile by critical-path stage.

The stages are the ones defined in docs/quality/testing-policy.md section 1. Prints a
Markdown table of line coverage, so CI can append it to the job summary:

    tests/coverage/critical_path.py build-cov/cov-wemu.info >> "$GITHUB_STEP_SUMMARY"

Lines only: lcov 2 counts functions per template instance in its summary and listing, which
the per-file FNF/FNH records do not match, so function rates are read from `lcov --list`.
"""

import fnmatch
import sys

STAGES = [
    ("1. Game loading", ["binary/Loader.cpp"]),
    ("2. PowerPC execution", ["cpu/interpreter/*", "cpu/jit/*", "cpu/instructions/*", "cpu/memory/*"]),
    ("3. OS emulation (HLE)", ["hle/Coreinit.cpp", "hle/CoreinitExtra.cpp", "hle/Fs.cpp", "hle/MemHeap.cpp"]),
    ("4. GX2 command processing", ["hle/Gx2.cpp", "gfx/Gx2Replayer.cpp"]),
    ("5. Shader translation and Vulkan", ["gfx/Latte*", "gfx/SpirvCompiler.cpp", "gfx/VulkanRasterBackend.cpp"]),
    ("6. Presentation, core side", ["video/*"]),
]
TARGET_CRITICAL = 80.0
TARGET_ALL = 70.0


def read_tracefile(path):
    """Yield (path relative to core/src, lines found, lines hit, functions found, functions hit)."""
    record = {}
    with open(path, encoding="utf-8") as tracefile:
        for line in tracefile:
            line = line.strip()
            if line.startswith("SF:"):
                record = {"SF": line[3:], "LF": 0, "LH": 0, "FNF": 0, "FNH": 0}
            elif ":" in line and line.split(":", 1)[0] in ("LF", "LH", "FNF", "FNH"):
                key, value = line.split(":", 1)
                record[key] = int(value)
            elif line == "end_of_record" and record:
                source = record["SF"]
                marker = "/core/src/"
                relative = source.split(marker, 1)[1] if marker in source else source
                yield relative, record["LF"], record["LH"], record["FNF"], record["FNH"]
                record = {}


def percent(hit, found):
    return 100.0 * hit / found if found else 100.0


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: critical_path.py <lcov tracefile>")
    stages = {name: [0, 0, 0, 0] for name, _ in STAGES}
    overall = [0, 0, 0, 0]
    for relative, lf, lh, fnf, fnh in read_tracefile(sys.argv[1]):
        counts = (lf, lh, fnf, fnh)
        overall = [a + b for a, b in zip(overall, counts)]
        for name, patterns in STAGES:
            if any(fnmatch.fnmatch(relative, pattern) for pattern in patterns):
                stages[name] = [a + b for a, b in zip(stages[name], counts)]
                break
    critical = [sum(values[i] for values in stages.values()) for i in range(4)]

    print("| Scope | Lines | Target |")
    print("|---|---|---|")
    for label, values, target in (("Critical path", critical, TARGET_CRITICAL), ("All WEMU core code", overall, TARGET_ALL)):
        lines = percent(values[1], values[0])
        status = "met" if lines >= target else "NOT met"
        print(f"| **{label}** | **{lines:.1f}%** ({values[1]:,} of {values[0]:,}) | >= {target:.0f}%: {status} |")
    print()
    print("| Stage | Lines |")
    print("|---|---|")
    for name, values in stages.items():
        print(f"| {name} | {percent(values[1], values[0]):.1f}% ({values[0]:,} lines) |")


if __name__ == "__main__":
    main()
