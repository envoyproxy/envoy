#!/usr/bin/env python3
"""Badges of main and the newest release branches, from the CI reports of months.

shields.io endpoint badges, as ``<out>/<branch>/<name>.json``:

- ``status``: whether CI passed on the newest commit of the branch which it has finished with,
  passing over those whose newest runs were cancelled, as when a newer commit superseded them.
- ``week`` and ``month``: how many of the commits which CI ran on in the last 7 days, and the
  last 30, fully passed, counted by day as the reports and the CI site count them.

Given the reports of this month and of the months before which the last 30 days reach into. A
branch with no commits which CI ran on in a period has a badge which says so, rather than none,
as the badge from before would otherwise be left in its place.
"""

import argparse
import datetime
import json
import pathlib
import re

# How far back the pass rates go, in days, by the name of their badge.
PERIODS = {"week": 7, "month": 30}


def version(branch):
    return tuple(int(n) for n in branch.removeprefix("release/v").split("."))


def branches(reports, releases):
    """main, and the newest `releases` release branches which any of the reports have."""
    names = {name for report in reports for name in report["branches"]}
    found = sorted((name for name in names if re.fullmatch(r"release/v\d+\.\d+", name)),
                   key=version,
                   reverse=True)
    return [name for name in ("main", *found[:releases]) if name in names]


def status(history):
    """`passing` or `failing`, of the newest commit whose newest runs all finished, and not
    all cancelled, or None."""
    for commit in sorted(history, key=lambda c: c["date"], reverse=True):
        latest = [outcomes[-1] for outcomes in commit["checks"].values() if outcomes]
        if not latest or "pending" in latest:
            continue
        passed = all(outcome in ("success", "skipped") for outcome in latest)
        # Cancelled, but nothing failed, is as when a newer commit superseded it.
        if not passed and all(outcome in ("success", "skipped", "cancelled") for outcome in latest):
            continue
        return "passing" if passed else "failing"
    return None


def rate(days, since):
    """How many of the commits CI ran on from the day `since` fully passed, as a percentage,
    and of how many."""
    with_ci = sum(day["commits_with_ci"] for date, day in days.items() if date >= since)
    not_green = sum(day["commits_not_green"] for date, day in days.items() if date >= since)
    if not with_ci:
        return None, 0
    return (with_ci - not_green) * 100 / with_ci, with_ci


def colour(rate):
    # The scale the reports and the site use: all, from 90%, from 80%, and below.
    return "brightgreen" if rate >= 100 else "yellow" if rate >= 90 else "orange" if rate >= 80 else "red"


def badges(reports, releases, today):
    """The badges, by branch and name."""
    made = {}
    for branch in branches(reports, releases):
        history = [c for r in reports for c in r["branches"].get(branch, {}).get("history", [])]
        days = {d: v for r in reports for d, v in r["branches"].get(branch, {}).get("days", {}).items()}
        found = {}
        outcome = status(history)
        if outcome:
            found["status"] = {
                "label": f"{branch} CI",
                "message": outcome,
                "color": "brightgreen" if outcome == "passing" else "red",
            }
        for name, period in PERIODS.items():
            since = (today - datetime.timedelta(days=period - 1)).isoformat()
            passed, of = rate(days, since)
            if passed is None:
                found[name] = {
                    "label": f"{branch} CI, last {period} days",
                    "message": "no CI",
                    "color": "lightgrey",
                }
                continue
            found[name] = {
                "label": f"{branch} CI, last {period} days",
                "message": "100%" if passed == 100 else f"{passed:.1f}%",
                "color": colour(passed),
            }
            print(f"{branch} last {period} days: {passed:.1f}% of {of}")
        if outcome:
            print(f"{branch}: {outcome}")
        made[branch] = found
    return made


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("reports", nargs="+", type=pathlib.Path, help="Reports of months (JSON)")
    parser.add_argument("--releases", type=int, default=4, help="How many release branches")
    parser.add_argument("--out", type=pathlib.Path, default=pathlib.Path("badge"))
    args = parser.parse_args()
    reports = [json.loads(path.read_text()) for path in args.reports if path.exists()]
    today = datetime.datetime.now(datetime.timezone.utc).date()
    for branch, found in badges(reports, args.releases, today).items():
        for name, badge in found.items():
            path = args.out / branch / f"{name}.json"
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(json.dumps({"schemaVersion": 1, **badge}))


if __name__ == "__main__":
    main()
