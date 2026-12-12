#!/usr/bin/env bash

# Prints a JSON file which is kept in the postsubmit artifact bucket, as it is there now, or
# `{}` if it is not there.
#
#   BUCKET=<bucket> kept.sh <its name in the bucket>
#
# Not by its public URL, nor with `alt=media` alone: the bucket serves what is public from caches
# for as long as the file says it may be cached, so for that long after it is replaced either
# can give what it was before. What is asked of a file is not cached, so it is asked which
# generation of it is there, and that one is fetched.

set -e -o pipefail

API="https://storage.googleapis.com/storage/v1/b/${BUCKET}/o/$(jq -rn --arg name "$1" '$name | @uri')"
ATTEMPTS=3
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

for attempt in $(seq "$ATTEMPTS"); do
    STATUS="$(curl -sS --retry 3 -o "${TMP}/generation.json" -w '%{http_code}' "${API}?fields=generation" || :)"
    case "$STATUS" in
        200) ;;
        404)
            echo '{}'
            exit 0 ;;
        *)
            echo "::error::$1 could not be asked of in the bucket (${STATUS:-no response})" >&2
            exit 1 ;;
    esac
    GENERATION="$(jq -r '.generation' "${TMP}/generation.json")"
    STATUS="$(curl -sS --retry 3 -o "${TMP}/kept.json" -w '%{http_code}' \
        "${API}?alt=media&generation=${GENERATION}" || :)"
    if [[ "$STATUS" == "200" ]]; then
        cat "${TMP}/kept.json"
        exit 0
    fi
    # As when it was replaced meanwhile, and that generation of it is gone.
    echo "$1 could not be fetched (${STATUS:-no response}), attempt ${attempt} of ${ATTEMPTS}" >&2
    sleep "$attempt"
done
echo "::error::$1 could not be fetched from the bucket" >&2
exit 1
