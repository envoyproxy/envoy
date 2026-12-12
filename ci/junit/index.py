#!/usr/bin/env python3
"""Index the runs kept in the bucket by month, for what shows them to find them.

Reads the `<run id>.json` (and `.partial.json`) of the runs of the days of a month, as `pack.py`
writes them, and writes `<out>/<month>.json`: the runs of that month, each with what was tested,
and failed, without its jobs, newest first. The runs are in a directory for each day, or in one
for the month, when all of its days were fetched at once.

With `--kept`, the index of each month as it was, of which the runs read replace those of the same
run, so that only the runs collected since need be read, rather than all of the month.
"""

import argparse
import json
import os
import re
import sys

# What is kept of a run in the index.
FIELDS = (
    "run_id", "workflow", "sha", "branch", "trigger", "created_at", "url",
    "tests", "failed")


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--runs", required=True,
        help=(
            "The runs of the months, as `<day>/<run id>.json` or `<month>/<run id>.json`: all of "
            "each month that is indexed, unless its index is in `--kept`."))
    parser.add_argument(
        "--kept",
        help=(
            "The index of each month as it was, as `<month>.json`, to which the runs read are "
            "added."))
    parser.add_argument("--out", required=True)
    args = parser.parse_args()
    os.makedirs(args.out, exist_ok=True)
    months = {}
    for day in sorted(os.listdir(args.runs)):
        if not re.fullmatch(r"\d{4}-\d{2}(-\d{2})?", day):
            continue
        names = set(os.listdir(os.path.join(args.runs, day)))
        for name in sorted(names):
            if not re.fullmatch(r"\d+(\.partial)?\.json", name):
                continue
            # A run which was partial, and then collected again in full, is the full one.
            if name.endswith(".partial.json") and name.replace(".partial", "") in names:
                continue
            try:
                with open(os.path.join(args.runs, day, name)) as f:
                    meta = json.load(f)
            except (OSError, json.JSONDecodeError) as e:
                print(f"{day}/{name}: not read ({e})")
                continue
            run = {key: meta[key] for key in FIELDS if key in meta}
            run["incomplete"] = bool(meta.get("incomplete")) or name.endswith(".partial.json")
            months.setdefault(day[:7], []).append(run)
    for month, runs in months.items():
        kept = os.path.join(args.kept, f"{month}.json") if args.kept else None
        if not kept or not os.path.exists(kept):
            continue
        with open(kept) as f:
            read = {run.get("run_id") for run in runs}
            runs.extend(run for run in json.load(f)["runs"] if run.get("run_id") not in read)
    for month, runs in sorted(months.items()):
        runs.sort(key=lambda run: run.get("created_at", ""), reverse=True)
        with open(os.path.join(args.out, f"{month}.json"), "w") as f:
            json.dump({"month": month, "runs": runs}, f, separators=(",", ":"))
        print(f"{month}: {len(runs)} runs")


if __name__ == "__main__":
    sys.exit(main())
