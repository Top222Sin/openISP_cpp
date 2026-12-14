#!/usr/bin/env python3
"""Compare native ISP benchmark JSON files, including runs on different devices."""
import argparse
import json
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runs", nargs="+", metavar="LABEL=FILE", help="results.json or isp_cli benchmark JSON")
    args = parser.parse_args()
    rows = []
    for run in args.runs:
        label, sep, path = run.partition("=")
        if not sep or not label or not path:
            parser.error("Use LABEL=FILE for each run")
        data = json.loads(Path(path).read_text())
        for row in data if isinstance(data, list) else [data]:
            if not {"peak_rss_kib", "yuv_fnv1a64"} <= row.keys():
                parser.error(f"{run}: enable stage 1 for every measured profile")
            rows.append((label, row))
    if not rows:
        parser.error("No benchmark results")
    first = rows[0][1]
    for key in ("width", "height", "warmup", "iterations", "yuv_fnv1a64"):
        if any(row[key] != first[key] for _, row in rows):
            parser.error(f"Cannot compare runs with different {key}")
    print(f"{first['width']}x{first['height']}  warmup={first['warmup']}  "
          f"iterations={first['iterations']}  YUV={first['yuv_fnv1a64']}")
    print("Device | Profile | Scheduler | Median ms | P90 ms | Peak MiB | First / current")
    print("--- | --- | --- | ---: | ---: | ---: | ---:")
    for label, row in rows:
        print(f"{label} | {row.get('profile', '-')} | {row.get('scheduler') or '-'} | "
              f"{row['median_ms']:.2f} | {row['p90_ms']:.2f} | {row['peak_rss_kib']/1024:.2f} | "
              f"{first['median_ms']/row['median_ms']:.2f}x")


if __name__ == "__main__":
    main()
