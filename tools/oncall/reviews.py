#!/usr/bin/env python3
"""How the reviews and CI of the open pull requests are going, for the on-call task list.

Writes what `oncall tasks --reviews` reads: the review state, comment counts and CI status of each
open pull request, which only GitHub's GraphQL API gives, and which is slow to ask of all of them:
about a second for every six.

So what was fetched last time is kept, as `--kept`, and a pull request is only asked about again
if it may have changed:

- One which has changed since, by its head commit or when it was updated, or which was not there,
  is fetched.
- One which has not, and whose CI had not finished, or had no checks, is fetched.
- One which has not, and whose CI had finished, is only asked what does not change it but may
  have changed, which is quicker: the state of its CI, how many checks it has, and whether it can
  be merged. Checks are added to a commit some time after it is pushed, a run may be run again,
  and its base branch moves. It is fetched if its CI differs, and whether it can be merged is
  kept as it is now said to be.

What this misses is a run which is run again and ends as it did before, with as many checks. So
all of them are fetched now and then, with `--all`.

A pull request which could not be fetched is as it was kept, if it was, and is else left out,
which `oncall tasks` says of the lists it makes. GitHub is only waited on for so long, as what
is kept is better than nothing.
"""

import argparse
import concurrent.futures
import datetime
import http.client
import json
import os
import sys
import time
import urllib.error
import urllib.request

GITHUB_GRAPHQL = os.environ.get("GITHUB_GRAPHQL_URL") or "https://api.github.com/graphql"
# How many pull requests are asked for at once, and how many requests are made at once. What is
# asked of each is heavy, and GitHub times out a request which asks too much.
BATCH = 25
STATE_BATCH = 100
WORKERS = 4
# How long a request is waited on, how many times it is made, and how long there is for all of
# them, in seconds, after which no more are made: the job this is run in has only so long.
TIMEOUT = 30
ATTEMPTS = 2
DEADLINE = 120

REVIEWS = """
number reviewDecision mergeable baseRefName
commits(last: 1) { nodes { commit { statusCheckRollup { state contexts(first: 50) {
  totalCount
  pageInfo { hasNextPage }
  nodes {
    ... on CheckRun {
      name status conclusion startedAt
      checkSuite { app { databaseId } workflowRun { workflow { databaseId } } } }
    ... on StatusContext { context state } } } } } } }
comments { totalCount }
reviewThreads { totalCount }
latestOpinionatedReviews(first: 20) { pageInfo { hasNextPage } nodes { state author { login } } }
"""
STATE = """
number mergeable
commits(last: 1) { nodes { commit { statusCheckRollup { state contexts { totalCount } } } } }
"""
QUERY = "query($ids: [ID!]!) { nodes(ids: $ids) { ... on PullRequest { %s } } }"


def graphql(query, ids, token, deadline):
    """The pull requests of these ids, by number, but for those which could not be had."""
    body = json.dumps({"query": query, "variables": {"ids": ids}}).encode()
    for attempt in range(ATTEMPTS):
        if time.monotonic() > deadline:
            print("  out of time, so not asked", file=sys.stderr)
            return {}
        request = urllib.request.Request(GITHUB_GRAPHQL, data=body)
        request.add_header("Authorization", f"Bearer {token}")
        request.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(request, timeout=TIMEOUT) as response:
                data = json.load(response)
        except (OSError, ValueError, http.client.HTTPException) as e:
            # Timeouts, dropped connections, responses cut short and GitHub's own errors, which
            # mostly pass.
            print(f"  request failed ({type(e).__name__}: {e})", file=sys.stderr)
            data = {}
        nodes = [node for node in (data.get("data") or {}).get("nodes") or [] if node]
        if nodes or attempt + 1 == ATTEMPTS:
            for error in data.get("errors") or []:
                print(f"  GraphQL: {error.get('message')}", file=sys.stderr)
            return {node["number"]: node for node in nodes if "number" in node}
        time.sleep(5 * (attempt + 1))


def fetch(query, pulls, size, token, deadline):
    """What is asked of these pull requests, by number, many at once."""
    ids = [pull["node_id"] for pull in pulls]
    batches = [ids[start:start + size] for start in range(0, len(ids), size)]
    fetched = {}
    with concurrent.futures.ThreadPoolExecutor(WORKERS) as pool:
        for nodes in pool.map(lambda batch: graphql(query, batch, token, deadline), batches):
            fetched.update(nodes)
    return fetched


def rollup(node):
    commits = ((node.get("commits") or {}).get("nodes") or [])
    return ((commits[0] or {}).get("commit") or {}).get("statusCheckRollup") if commits else None


def state(node):
    return (rollup(node) or {}).get("state")


def checks(node):
    """How many checks it has, or none if that is not said."""
    return ((rollup(node) or {}).get("contexts") or {}).get("totalCount")


def settled(node):
    """Whether it is one which changes only by what it is quick to ask of it."""
    return (
        finished(node)
        and state(node) in ("SUCCESS", "FAILURE", "ERROR")
        and checks(node) is not None)


def moved(now, was):
    """Whether the CI which was asked of it now is not what it was, so that it is to be fetched."""
    return not now or state(now) != state(was) or checks(now) != checks(was)


def merged(now, was):
    """What it was, with whether it can be merged as it is now said to be.

    GitHub works that out when it is asked, and says that it does not know until it has, which
    is not that it changed: then it is as it was, and is asked again next time.
    """
    if now.get("mergeable") in (None, "UNKNOWN", was.get("mergeable")):
        return was
    return {**was, "mergeable": now["mergeable"]}


def finished(node):
    """Whether all of its checks have finished, so that they change only if one is run again."""
    contexts = (rollup(node) or {}).get("contexts") or {}
    if (contexts.get("pageInfo") or {}).get("hasNextPage"):
        return False
    for context in contexts.get("nodes") or []:
        if not context:
            return False
        if "status" in context:
            if context["status"] != "COMPLETED":
                return False
        elif context.get("state") in (None, "PENDING", "EXPECTED"):
            return False
    return True


def documents(path):
    """The JSON documents of a file, which `gh api --paginate` writes one after another."""
    with open(path) as f:
        text = f.read()
    decoder, at = json.JSONDecoder(), 0
    while at < len(text):
        if text[at].isspace():
            at += 1
            continue
        document, at = decoder.raw_decode(text, at)
        yield document


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--pulls", required=True,
        help="The open pull requests, as GitHub's REST API lists them, a page after another.")
    parser.add_argument("--kept", help="What was written as `--keep` last time, if it is there.")
    parser.add_argument("--all", action="store_true", help="Fetch all of them, whatever is kept.")
    parser.add_argument("--out", required=True, help="Where to write what `oncall tasks` reads.")
    parser.add_argument("--keep", required=True, help="Where to write what to give as `--kept`.")
    args = parser.parse_args()
    token = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN")
    # When this is of, by which what is kept is known to be newer than what is there, or not.
    generated = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    pulls = {
        pull["number"]: pull
        for page in documents(args.pulls)
        for pull in page}
    kept = {}
    if args.kept and os.path.exists(args.kept):
        try:
            with open(args.kept) as f:
                kept = {
                    int(number): {"seen": was["seen"], "node": was["node"]}
                    for number, was in json.load(f)["pulls"].items()}
        except (OSError, ValueError, KeyError, TypeError, AttributeError) as e:
            print(f"::warning::What was kept of the reviews could not be read ({e})")

    # What each is now, by which it is known to have changed.
    def seen(pull):
        return [pull["updated_at"], pull["head"]["sha"]]

    deadline = time.monotonic() + DEADLINE
    asked, wanted = [], []
    for number, pull in pulls.items():
        was = None if args.all else kept.get(number)
        if was and was["seen"] == seen(pull) and settled(was["node"]):
            asked.append(pull)
        else:
            wanted.append(pull)

    with concurrent.futures.ThreadPoolExecutor(2) as pool:
        states = pool.submit(fetch, QUERY % STATE, asked, STATE_BATCH, token, deadline)
        fetched = pool.submit(fetch, QUERY % REVIEWS, wanted, BATCH, token, deadline).result()
        states = states.result()
    # Those which are not as they were, or of which it could not be said.
    again = [
        pull for pull in asked
        if moved(states.get(pull["number"]), kept[pull["number"]]["node"])]
    fetched.update(fetch(QUERY % REVIEWS, again, BATCH, token, deadline))
    same = {
        number: merged(states[number], kept[number]["node"])
        for number in {pull["number"] for pull in asked} - {pull["number"] for pull in again}}

    keep, stale, missing = {}, [], []
    for number, pull in pulls.items():
        if number in fetched:
            keep[number] = {"seen": seen(pull), "node": fetched[number]}
        elif number in same:
            keep[number] = {"seen": kept[number]["seen"], "node": same[number]}
        elif number in kept:
            # As it was, and as it was seen then, so that it is fetched again next time.
            keep[number] = kept[number]
            stale.append(number)
        else:
            missing.append(number)
    print(
        f"{len(pulls)} open pull requests: {len(wanted)} fetched, "
        f"{len(asked)} asked if they changed, of which {len(again)} had and were fetched")
    if stale:
        print(f"::warning::{len(stale)} pull requests could not be fetched, and are as they were")
    if missing:
        print(f"::warning::{len(missing)} pull requests could not be fetched, and are left out")
    if pulls and not keep:
        return 1

    nodes = [keep[number]["node"] for number in sorted(keep)]
    with open(args.out, "w") as f:
        json.dump({"data": {"repository": {"pullRequests": {"nodes": nodes}}}}, f)
    with open(args.keep, "w") as f:
        json.dump({"generated": generated, "pulls": keep}, f, separators=(",", ":"))


if __name__ == "__main__":
    sys.exit(main())
