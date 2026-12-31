#!/usr/bin/env bash

# Writes `manifest.json` to the postsubmit artifact bucket: what there is of the data the CI
# site is of, by the bucket's own hash of each file, when it was updated and how often it is,
# and the release of the site. So that a page of the site which is open keeps up with it,
# fetching again only what changed.
#
#   BUCKET=<bucket> EVERY=<seconds> manifest.sh
#
# It is of what is in the bucket, so it is written after whatever updates that, by each job
# which does. Two of them may do so at once, and the one which listed the bucket first would
# then put what it saw in place of what the other did. So it is only written if the manifest
# is still the one which was there before the bucket was listed, and made again if not.

set -e -o pipefail

API="https://storage.googleapis.com/storage/v1/b/${BUCKET}/o"
ATTEMPTS=4

status () {
    # The status of a request, with what it gave as the file named.
    curl -sS --retry 3 -o "$1" -w '%{http_code}' "$2" || :
}

for attempt in $(seq "$ATTEMPTS"); do
    # Which manifest is there, or 0 if none is, which is what says so to the bucket.
    STATUS="$(status generation.json "${API}/manifest.json?fields=generation")"
    case "$STATUS" in
        200) GENERATION="$(jq -r '.generation' generation.json)" ;;
        404) GENERATION=0 ;;
        *)
            echo "::error::The manifest which is there could not be asked of (${STATUS:-no response})"
            exit 1 ;;
    esac
    # The bucket's own hash of each file, as it lists them, of what the site reads.
    for prefix in stats/month/ stats/year/ stats/badge/ stats/checked.json junit/months/ oncall/; do
        curl -sSf --retry 3 "${API}?prefix=${prefix}&fields=items(name,md5Hash),nextPageToken" \
            | jq -e 'if .nextPageToken then error("more than a page of \(.items | length)") else .items // [] end'
    done | jq -s 'add | map({(.name): .md5Hash}) | add // {}' > files.json
    # What release of the site is there, or none, if none is. Anything else stops here, rather
    # than a site which is not known replacing one which is.
    STATUS="$(status release.txt "https://storage.googleapis.com/${BUCKET}/ci/release.txt")"
    case "$STATUS" in
        200) SITE="$(< release.txt)" ;;
        403|404) SITE="" ;;
        *)
            echo "::error::The release of the site could not be fetched (${STATUS:-no response})"
            exit 1 ;;
    esac
    jq -n --arg updated "$(date -u +%Y-%m-%dT%H:%M:%SZ)" --argjson every "$EVERY" --arg site "$SITE" \
        --slurpfile files files.json \
        '{updated: $updated, every: $every, site: $site, files: $files[0]}' > manifest.json
    jq -e '.files | length > 0' manifest.json > /dev/null
    jq -c '{updated, every, site, files: (.files | length)}' manifest.json
    # Not cached, as it is what says that the rest changed.
    if gcloud storage cp --content-type=application/json --cache-control=no-cache \
            --if-generation-match="$GENERATION" manifest.json "gs://${BUCKET}/manifest.json"; then
        echo "Uploaded \`gs://${BUCKET}/manifest.json\`" >> "${GITHUB_STEP_SUMMARY:-/dev/null}"
        exit 0
    fi
    echo "::warning::The manifest was not written, as when another was meanwhile (attempt ${attempt} of ${ATTEMPTS})"
    sleep "$attempt"
done
echo "::error::The manifest could not be written"
exit 1
