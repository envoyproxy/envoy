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
- One which has not, and whose CI had finished and failed, is only asked whether its CI is still
  failed, which is quicker, and fetched if not: a run of it may have been run again, which does
  not change the pull request.
- One which has not, and whose CI had finished and passed, is left as it was.

What this misses is what changes without the pull request changing or its CI leaving the state it
was in: whether it can be merged, as its base branch moves, and a run which is run again and ends
as it did before. So all of them are fetched now and then, with `--all`.

A pull request which could not be fetched is as it was kept, if it was, and is else left out,
which `oncall tasks` says of the lists it makes.
"""

import argparse
import concurrent.futures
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
ATTEMPTS = 3

REVIEWS = """
number reviewDecision mergeable baseRefName
commits(last: 1) { nodes { commit { statusCheckRollup { state contexts(first: 50) {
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
STATE = "number commits(last: 1) { nodes { commit { statusCheckRollup { state } } } }"
QUERY = "query($ids: [ID!]!) { nodes(ids: $ids) { ... on PullRequest { %s } } }"


def graphql(query, ids, token):
    """The pull requests of these ids, by number, but for those which could not be had."""
    body = json.dumps({"query": query, "variables": {"ids": ids}}).encode()
    for attempt in range(ATTEMPTS):
        request = urllib.request.Request(GITHUB_GRAPHQL, data=body)
        request.add_header("Authorization", f"Bearer {token}")
        request.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(request, timeout=60) as response:
                data = json.load(response)
        except (OSError, ValueError) as e:
            # Timeouts, dropped connections and GitHub's own errors, which mostly pass.
            print(f"  request failed ({e})", file=sys.stderr)
            data = {}
        nodes = [node for node in (data.get("data") or {}).get("nodes") or [] if node]
        if nodes or attempt + 1 == ATTEMPTS:
            for error in data.get("errors") or []:
                print(f"  GraphQL: {error.get('message')}", file=sys.stderr)
            return {node["number"]: node for node in nodes if "number" in node}
        time.sleep(5 * (attempt + 1))


def fetch(query, pulls, size, token):
    """What is asked of these pull requests, by number, many at once."""
    ids = [pull["node_id"] for pull in pulls]
    batches = [ids[start:start + size] for start in range(0, len(ids), size)]
    fetched = {}
    with concurrent.futures.ThreadPoolExecutor(WORKERS) as pool:
        for nodes in pool.map(lambda batch: graphql(query, batch, token), batches):
            fetched.update(nodes)
    return fetched


def rollup(node):
    commits = ((node.get("commits") or {}).get("nodes") or [])
    return ((commits[0] or {}).get("commit") or {}).get("statusCheckRollup") if commits else None


def state(node):
    return (rollup(node) or {}).get("state")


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

    same, failed, wanted = {}, [], []
    for number, pull in pulls.items():
        was = None if args.all else kept.get(number)
        if not was or was["seen"] != seen(pull) or not finished(was["node"]):
            wanted.append(pull)
        elif state(was["node"]) == "SUCCESS":
            same[number] = was["node"]
        elif state(was["node"]) in ("FAILURE", "ERROR"):
            failed.append(pull)
        else:
            wanted.append(pull)

    with concurrent.futures.ThreadPoolExecutor(2) as pool:
        states = pool.submit(fetch, QUERY % STATE, failed, STATE_BATCH, token)
        fetched = pool.submit(fetch, QUERY % REVIEWS, wanted, BATCH, token).result()
        states = states.result()
    # Those which were failed and are not now, or of which it could not be said.
    again = [
        pull for pull in failed
        if state(states.get(pull["number"]) or {}) != state(kept[pull["number"]]["node"])]
    fetched.update(fetch(QUERY % REVIEWS, again, BATCH, token))
    for pull in failed:
        if pull["number"] not in {pull["number"] for pull in again}:
            same[pull["number"]] = kept[pull["number"]]["node"]

    keep, stale, missing = {}, [], []
    for number, pull in pulls.items():
        if number in fetched:
            keep[number] = {"seen": seen(pull), "node": fetched[number]}
        elif number in same:
            keep[number] = kept[number]
        elif number in kept:
            # As it was, and as it was seen then, so that it is fetched again next time.
            keep[number] = kept[number]
            stale.append(number)
        else:
            missing.append(number)
    print(
        f"{len(pulls)} open pull requests: {len(wanted) + len(again)} fetched, "
        f"{len(failed) - len(again)} of {len(failed)} still failed, "
        f"{len(same) - len(failed) + len(again)} as they were")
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
        json.dump({"pulls": keep}, f, separators=(",", ":"))


if __name__ == "__main__":
    sys.exit(main())
