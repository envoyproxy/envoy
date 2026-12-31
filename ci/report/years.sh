#!/usr/bin/env bash

# Prints the years whose index the CI site's year pages need made again, one to a line: those
# which have reports of months in the postsubmit artifact bucket, and whose index is not there,
# is of another version, or has other hashes of those months than the bucket does.
#
#   BUCKET=<bucket> PREFIX=<prefix> years.sh <this month, YYYY-MM>
#
# This month is left out of the comparison: its report changes every few minutes, and the site
# reads this month from its report, which it fetches anyway. So an index is made again when a
# month before this one changes, as at the end of a month, and not on every run. This year and
# the one before are looked at, as the last month of the one before is replaced after it ends.

set -e -o pipefail

THIS_MONTH="$1"
if ! [[ "$THIS_MONTH" =~ ^([0-9]{4})-[0-9]{2}$ ]]; then
    echo "usage: years.sh <YYYY-MM>" >&2
    exit 2
fi
THIS_YEAR="${BASH_REMATCH[1]}"
# The version of the index which the site reads.
VERSION=1
API="https://storage.googleapis.com/storage/v1/b/${BUCKET}/o"
HERE="$(dirname "${BASH_SOURCE[0]}")"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

for year in $((THIS_YEAR - 1)) "$THIS_YEAR"; do
    # The bucket's own hash of each report of a month of the year, as it lists them, which is
    # what the manifest gives the site, and the index has to match.
    curl -sSf --retry 3 -o "${TMP}/listed.json" \
        "${API}?prefix=${PREFIX}/month/${year}-&fields=items(name,md5Hash),nextPageToken"
    listed="$(jq -cS --arg prefix "${PREFIX}/month/" --arg this "$THIS_MONTH" '
        if .nextPageToken then error("more than a page of reports") else . end
        | [.items // [] | .[]
           | {key: (.name | ltrimstr($prefix) | rtrimstr(".json")), value: .md5Hash}
           | select(.key | test("^[0-9]{4}-[0-9]{2}$"))
           | select(.key != $this)]
        | from_entries' "${TMP}/listed.json")"
    if [[ "$listed" == "{}" ]]; then
        continue
    fi
    BUCKET="$BUCKET" "${HERE}/kept.sh" "${PREFIX}/year/${year}.json" > "${TMP}/index.json"
    indexed="$(jq -cS --arg this "$THIS_MONTH" --argjson version "$VERSION" '
        if .version == $version then .hashes // {} | del(.[$this]) else null end' "${TMP}/index.json")"
    if [[ "$listed" != "$indexed" ]]; then
        echo "$year"
    fi
done
