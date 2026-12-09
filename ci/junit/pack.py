#!/usr/bin/env python3
"""Pack the JUnit XML that collect.py collected as it is kept in the bucket.

Each run, `<in>/<workflow>/<run id>/` with its `run.json` and the XML of its jobs, becomes, under
`<out>/<day the run was created>/`:

- `<run id>.tar.gz`, of the run's directory, if any XML was collected for it.
- `<run id>.json`, its `run.json`, which says that the run was collected, whether or not any tests
  were executed in it. A run that could not all be looked at is `<run id>.partial.json` instead,
  so that it is collected again.

The JSON has what the XML says, in brief, for what shows it to read without the archive: how
many targets were tested and their cases, and which targets failed. A sharded target has XML for
each shard, and failed if any of them did. CI does not retry tests, so there is nothing flaky to
tell from this.

With `--resummarise`, the JSON of runs already packed is made again from their archives, for when
what is said of them changes.

The JSON is for finding runs without opening their archives, and is to be uploaded after them,
as it is what says that a run is there.
"""

import argparse
import base64
import json
import os
import re
import sys
import tarfile
import tempfile
import xml.etree.ElementTree as ET

from collect import ENGFLOW, EXECUTION_RE

# How many failed targets are listed for a run, at most, and how much of a message.
MAX_LISTED = 200
MAX_MESSAGE = 300
# How many of a target's failed cases are named.
MAX_CASES = 10
# An EngFlow invocation id, as the XML is tagged with it.
INVOCATION_RE = re.compile(r"[0-9a-f-]{36}")


def shard(path):
    # (target, whether it passed, its failed cases, the first failure's message, cases, seconds,
    # the EngFlow invocation that ran it, the EngFlow execution that failed) for the XML of one
    # shard of a target, or the whole of it if it is not sharded.
    try:
        root = ET.parse(path).getroot()
    except (ET.ParseError, OSError) as e:
        print(f"{path}: not read ({e})")
        return None
    tags = {
        prop.get("name"): prop.get("value", "")
        for prop in root.iter("property")}
    target = tags.get("dd_tags[envoy.target]", "")
    invocation = tags.get("dd_tags[envoy.engflow_invocation]", "")
    execution = tags.get("dd_tags[envoy.engflow_execution]", "")
    cases = failed = 0
    names, message, seconds = [], "", 0.0
    for case in root.iter("testcase"):
        cases += 1
        try:
            seconds += float(case.get("time") or 0)
        except ValueError:
            pass
        bad = case.find("failure")
        if bad is None:
            bad = case.find("error")
        if bad is not None:
            failed += 1
            name = ".".join(part for part in (case.get("classname"), case.get("name")) if part)
            if len(names) < MAX_CASES:
                names.append(name)
            if not message:
                message = (bad.get("message") or bad.text or "").strip()[:MAX_MESSAGE]
    return target, failed == 0, names, message, cases, seconds, invocation, execution


def summarise(src, meta):
    # The tests of a run, in brief, from the XML of its jobs.
    targets = {}
    for job in sorted(meta.get("jobs", {})):
        job_dir = os.path.join(src, job)
        for top, _, names in os.walk(job_dir):
            for name in sorted(names):
                if not name.endswith(".xml"):
                    continue
                result = shard(os.path.join(top, name))
                if not result or not result[0]:
                    continue
                targets.setdefault((job, result[0]), []).append(result)
    summary = {"targets": len(targets), "cases": 0, "seconds": 0.0, "failed": 0}
    failed = []
    for (job, target), shards in sorted(targets.items()):
        summary["cases"] += sum(s[4] for s in shards)
        summary["seconds"] += sum(s[5] for s in shards)
        bad = [s for s in shards if not s[1]]
        if not bad:
            continue
        summary["failed"] += 1
        entry = {
            "target": target,
            "job": meta["jobs"][job].get("leg", job),
            "shards": len(shards),
            "failed_shards": len(bad),
            "cases": [case for s in bad for case in s[2]][:MAX_CASES],
            "message": bad[0][3],
        }
        # Where the failure can be read: EngFlow's page of the execution that failed, with its
        # log, or if that is not known, of the target in the invocation that ran its first failed
        # shard.
        if EXECUTION_RE.fullmatch(bad[0][7]):
            entry["log"] = f"{ENGFLOW}/actions/executions/{bad[0][7]}"
        elif INVOCATION_RE.fullmatch(bad[0][6]):
            label = base64.b64encode(target.encode()).decode()
            entry["log"] = f"{ENGFLOW}/invocations/default/{bad[0][6]}#targets-{label}"
        failed.append(entry)
    summary["seconds"] = round(summary["seconds"], 1)
    return summary, failed[:MAX_LISTED]


def resummarise(runs):
    # Says again what the archives of runs already packed (`<day>/<run id>.tar.gz`) have in them,
    # in the JSON beside each.
    done = 0
    for day in sorted(os.listdir(runs)):
        for name in sorted(os.listdir(os.path.join(runs, day))):
            if not name.endswith(".tar.gz"):
                continue
            run_id = name[:-len(".tar.gz")]
            for json_name in (f"{run_id}.json", f"{run_id}.partial.json"):
                path = os.path.join(runs, day, json_name)
                if os.path.exists(path):
                    break
            else:
                print(f"{day}/{name}: no JSON beside it")
                continue
            with open(path) as f:
                meta = json.load(f)
            with tempfile.TemporaryDirectory() as tmp:
                with tarfile.open(os.path.join(runs, day, name)) as tar:
                    tar.extractall(tmp, filter="data")
                meta["tests"], meta["failed"] = summarise(os.path.join(tmp, run_id), meta)
            meta.pop("flaky", None)
            with open(path, "w") as f:
                json.dump(meta, f)
            done += 1
    print(f"{done} runs said again")


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--junit-dir", default="junit")
    parser.add_argument("--out")
    parser.add_argument("--resummarise", metavar="RUNS")
    args = parser.parse_args()
    if args.resummarise:
        return resummarise(args.resummarise)
    if not args.out:
        parser.error("--out is needed to pack")
    runs = archives = 0
    for workflow in sorted(os.listdir(args.junit_dir)) if os.path.isdir(args.junit_dir) else []:
        for run_id in sorted(os.listdir(os.path.join(args.junit_dir, workflow))):
            src = os.path.join(args.junit_dir, workflow, run_id)
            try:
                with open(os.path.join(src, "run.json")) as f:
                    meta = json.load(f)
            except (FileNotFoundError, NotADirectoryError, json.JSONDecodeError) as e:
                print(f"{src}: no run.json ({e})")
                continue
            day = (meta.get("created_at") or "")[:10]
            if not run_id.isdigit() or not re.fullmatch(r"\d{4}-\d{2}-\d{2}", day):
                print(f"{src}: unexpected run ({run_id}, created {day!r})")
                continue
            dest = os.path.join(args.out, day)
            os.makedirs(dest, exist_ok=True)
            if any(name.endswith(".xml") for _, _, names in os.walk(src) for name in names):
                with tarfile.open(os.path.join(dest, f"{run_id}.tar.gz"), "w:gz") as tar:
                    tar.add(src, arcname=run_id)
                archives += 1
                meta["tests"], meta["failed"] = summarise(src, meta)
            name = f"{run_id}.partial.json" if meta.get("incomplete") else f"{run_id}.json"
            with open(os.path.join(dest, name), "w") as f:
                json.dump(meta, f)
            runs += 1
    print(f"{runs} runs, {archives} with XML")


if __name__ == "__main__":
    sys.exit(main())
