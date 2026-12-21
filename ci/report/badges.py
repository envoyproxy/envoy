#!/usr/bin/env python3
"""Badges of main and the newest release branches, from the CI reports of months.

As ``<out>/<branch>/<name>.json``, as shields.io and the CI site read them, and as
``<out>/<branch>/<name>.svg``, drawn as shields.io draws them, to be shown as they are, rather
than through shields.io, which keeps them for at least five minutes:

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
import html
import json
import pathlib
import re

# How far back the pass rates go, in days, by the name of their badge.
PERIODS = {"week": 7, "month": 30}

# What each badge says it is, when it is drawn, beside the branch it is of.
LABELS = {"status": "CI", "week": "last week", "month": "last month"}

# The colours, by the names shields.io has for them, as it draws them.
COLOURS = {
    "brightgreen": "#4b0",
    "yellow": "#d8b800",
    "orange": "#ea7233",
    "red": "#dd4343",
    "lightgrey": "#939393",
}

# How wide each of the characters from " " to "~" is in 11px Verdana, as shields.io measures
# them, from anafanafo (https://github.com/metabolize/anafanafo, MIT licensed). Others are as
# wide as "m".
WIDTHS = (
    3.87, 4.33, 5.05, 9, 6.99, 11.84, 7.99, 2.95, 5, 5, 6.99, 9, 4, 5, 4, 5,
    6.99, 6.99, 6.99, 6.99, 6.99, 6.99, 6.99, 6.99, 6.99, 6.99, 5, 5, 9, 9, 9, 6,
    11, 7.52, 7.54, 7.68, 8.48, 6.96, 6.32, 8.53, 8.27, 4.63, 5, 7.62, 6.12, 9.27, 8.23, 8.66,
    6.63, 8.66, 7.65, 7.52, 6.78, 8.05, 7.52, 10.88, 7.54, 6.77, 7.54, 5, 5, 5, 9, 6.99,
    6.99, 6.61, 6.85, 5.73, 6.85, 6.55, 3.87, 6.85, 6.96, 3.02, 3.79, 6.51, 3.02, 10.7, 6.96, 6.68,
    6.85, 6.85, 4.69, 5.73, 4.33, 6.96, 6.51, 9, 6.51, 6.51, 5.78, 6.98, 5, 6.98, 9,
)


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


def text_width(text):
    """How wide a text is drawn, as shields.io has it: rounded down, then up to odd."""
    width = int(sum(WIDTHS[ord(c) - 32] if " " <= c <= "~" else WIDTHS[ord("m") - 32] for c in text))
    return width if width % 2 else width + 1


def svg(label, message, color):
    """A badge as shields.io draws it, in its flat style."""
    label_width, message_width = text_width(label), text_width(message)
    left, right = label_width + 10, message_width + 10
    width = left + right
    fill = COLOURS.get(color, color)
    title = html.escape(f"{label}: {message}")

    def text(x, length, value):
        value = html.escape(value)
        return (
            f'<g transform="scale(.1)"><g aria-hidden="true" fill="#010101">'
            f'<text x="{x}" y="150" fill-opacity=".8" filter="url(#blur)" textLength="{length}">{value}</text>'
            f'<text x="{x}" y="150" fill-opacity=".3" textLength="{length}">{value}</text></g>'
            f'<text x="{x}" y="140" textLength="{length}">{value}</text></g>')

    return (
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="20" role="img" aria-label="{title}">'
        f'<title>{title}</title>'
        '<filter id="blur"><feGaussianBlur stdDeviation="16"/></filter>'
        '<linearGradient id="s" x2="0" y2="100%"><stop offset="0" stop-color="#bbb" stop-opacity=".1"/>'
        '<stop offset="1" stop-opacity=".1"/></linearGradient>'
        f'<clipPath id="r"><rect width="{width}" height="20" rx="3"/></clipPath>'
        f'<g clip-path="url(#r)"><rect width="{left}" height="20" fill="#555"/>'
        f'<rect x="{left}" width="{right}" height="20" fill="{fill}"/>'
        f'<rect width="{width}" height="20" fill="url(#s)"/></g>'
        '<g fill="#fff" text-anchor="middle" font-family="Verdana,Geneva,DejaVu Sans,sans-serif" '
        'text-rendering="geometricPrecision" font-size="110">'
        + text(round((5 + label_width / 2 + 1) * 10), label_width * 10, label)
        + text(round((left + 5 + message_width / 2 - 1) * 10), message_width * 10, message)
        + '</g></svg>')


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
            path.with_suffix(".svg").write_text(svg(LABELS[name], badge["message"], badge["color"]))


if __name__ == "__main__":
    main()
