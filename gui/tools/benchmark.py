"""Run a repeatable desktop session and measure presented frames, including stalls.

Use a separate copy of the title and save data. The game runs normally and can save.
Input is a JSON array, for example [{"frame": 1, "buttons": 0}]. Supply --content
for an update RPX to overlay the original game's content directory.
"""
import argparse
import csv
import json
import math
import os
from pathlib import Path
import subprocess


def summarize(path, start, end):
    with path.open(newline="") as stream:
        samples = [(int(r["sequence"]), float(r["presented_seconds"]))
                   for r in csv.DictReader(stream) if start <= int(r["sequence"]) <= end]
    if [n for n, _ in samples] != list(range(start, end + 1)):
        raise ValueError("Missing or out-of-order frames")
    times = [t for _, t in samples]
    intervals = sorted(1000 * (b - a) for a, b in zip(times, times[1:]))
    if intervals[0] < 0 or times[-1] <= times[0]:
        raise ValueError("Invalid presentation times")
    return {"start": start, "end": end, "fps": len(intervals) / (times[-1] - times[0]),
            "p95_ms": intervals[math.ceil(0.95 * len(intervals)) - 1],
            "worst_ms": intervals[-1], "over_33ms": sum(t > 1000 / 30 for t in intervals)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("exe", "rpx", "script", "output"):
        parser.add_argument(name, type=Path)
    parser.add_argument("--content", type=Path)
    parser.add_argument("--start", type=int, default=61)
    parser.add_argument("--end", type=int, default=360)
    parser.add_argument("--socket", action="store_true", help="Use the socket fallback on Windows")
    args = parser.parse_args()
    if not 1 <= args.start < args.end:
        parser.error("Expected 1 <= start < end")
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    config = output / "config.json"
    values = {"rpx": str(args.rpx.resolve(strict=True)), "script": str(args.script.resolve(strict=True)),
              "measureFrom": args.start, "frames": args.end, "output": str(output), "checkpoints": False}
    if args.content:
        values["content"] = str(args.content.resolve(strict=True))
    config.write_text(json.dumps(values))
    env = dict(os.environ, QT_WEMU_SESSION_PROBE=str(config), QT_WEMU_SOCKET_FRAMES=str(int(args.socket)))
    subprocess.run([str(args.exe.resolve(strict=True)), "--library", str(output)], env=env, check=True)
    stats = summarize(output / "frames.csv", args.start, args.end)
    print(json.dumps(stats, indent=2))


if __name__ == "__main__":
    main()
