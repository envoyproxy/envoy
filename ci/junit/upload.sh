#!/usr/bin/env bash

# Uploads the JUnit XML which `collect.py` collected and `pack.py` packed to the postsubmit
# artifact bucket, as `junit/runs/<day>/<run id>.*`, and makes the index of each month's runs
# again, as `junit/months/<month>.json`, for the CI site to read.
#
# Usage: BUCKET=<bucket> MONTHS="<YYYY-MM> ..." [REINDEX=true] upload.sh <runs dir>
#
# The runs directory can be missing or empty, when nothing was collected. The months are then
# only indexed with `REINDEX`, which makes each index again from all of the month's runs.

set -e

SOURCE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RUNS="${1:?The directory of the runs is needed}"

mkdir -p "$RUNS"
cd "$RUNS"
if [[ -z "$BUCKET" ]]; then
    echo "::error::No artifact bucket configured"
    exit 1
fi
URL="gs://${BUCKET}/junit/runs"
shopt -s nullglob
# What is under a prefix, which is nothing, rather than a failure, when nothing is.
listing () {
    local out err
    err="$(mktemp)"
    if out="$(gcloud storage ls "$1" 2> "$err")"; then
        rm -f "$err"
        printf '%s\n' "$out"
        return
    fi
    if grep -q "matched no objects" "$err"; then
        rm -f "$err"
        return
    fi
    cat "$err" >&2
    rm -f "$err"
    return 1
}
# What is there already, by day. A listing which fails stops here, as what is uploaded
# depends on it.
DAYS="$(listing "${URL}/")"
upload_day () {
    local day="$1" THERE="" partial json id archives jsons stale
    if grep -q "/${day}/$" <<< "$DAYS"; then
        THERE="$(listing "${URL}/${day}/")"
    fi
    there () { grep -qx "${URL}/${day}/$1" <<< "$THERE"; }
    # A run that is complete in the bucket, and was only partly collected again, is left
    # as it was rather than replaced with less.
    for partial in "${day}"/*.partial.json; do
        id="$(basename "$partial" .partial.json)"
        if there "${id}.json"; then
            echo "${day}/${id}: complete in the bucket already, and partial again, so kept as it was"
            rm -f "$partial" "${day}/${id}.tar.gz"
        fi
    done
    # A run collected again in which no XML was found, as when it was rerun with nothing
    # executed, or its invocations are no longer kept, is left as it was: the archive in
    # the bucket may be the only copy left, so it is never replaced with nothing.
    for json in "${day}"/*.json; do
        id="$(basename "$json" .json)"
        if [[ "$id" == *.partial ]]; then
            continue
        fi
        if [[ ! -f "${day}/${id}.tar.gz" ]] && there "${id}.tar.gz"; then
            echo "${day}/${id}: nothing collected again, so the archive in the bucket is kept"
            rm -f "$json"
        fi
    done
    archives=("${day}"/*.tar.gz)
    # The archives first, as it is the JSON that says that a run is there. Not cached, as
    # a run collected again replaces them in place, and the index of the month says what
    # they are now.
    if [[ ${#archives[@]} -gt 0 ]]; then
        gcloud storage cp --content-type=application/gzip --cache-control=no-cache \
            "${archives[@]}" "${URL}/${day}/"
    fi
    jsons=("${day}"/*.json)
    if [[ ${#jsons[@]} -gt 0 ]]; then
        gcloud storage cp --content-type=application/json --cache-control=no-cache \
            "${jsons[@]}" "${URL}/${day}/"
    fi
    # Partial collections of runs which are complete now, as of this one or of one
    # before, removed once the complete one is there.
    stale=()
    while read -r partial; do
        id="${partial%.partial.json}"
        if [[ -f "${day}/${id}.json" ]] || there "${id}.json"; then
            stale+=("${URL}/${day}/${partial}")
        fi
    done < <(grep -o '[^/]*\.partial\.json$' <<< "$THERE" || :)
    if [[ ${#stale[@]} -gt 0 ]]; then
        gcloud storage rm "${stale[@]}"
    fi
}
# Each day on its own, so that one which fails does not stop the rest, nor the index, which is
# then made from what is in the bucket, as what of that day is there is not known.
failed=0
for day in */; do
    day="${day%/}"
    set +e
    (set -e; upload_day "$day")
    status=$?
    set -e
    if [[ "$status" -ne 0 ]]; then
        echo "::error::Not all of ${day} could be uploaded"
        failed=1
        REINDEX=true
    fi
done
summary () {
    {
        echo "### JUnit uploaded to \`${URL}\`"
        echo
        echo "$(find . -name '*.json' | wc -l) runs, $(find . -name '*.tar.gz' | wc -l) with XML,"
        echo "$(du -sh . | cut -f1) in all"
    } >> "${GITHUB_STEP_SUMMARY:-/dev/stdout}"
}
# The index of each month of the window, of all of its runs that are kept, those of earlier
# collections too. It is as it was if nothing was uploaded. Otherwise the runs uploaded now are
# added to it as it was, or, when asked to be, or there is none, it is made again from all of the
# month's runs in the bucket, which also mends one that missed some.
uploaded=(*/*.json)
if [[ "$REINDEX" != "true" && ${#uploaded[@]} -eq 0 ]]; then
    echo "Nothing was uploaded, so the index of each month is as it was"
    summary
    exit 0
fi
mkdir -p ../kept ../index ../months
INDEXES="$(listing "gs://${BUCKET}/junit/months/")"
ADDED=" "
FULL=()
for month in ${MONTHS}; do
    if [[ "$REINDEX" != "true" ]] && grep -qx "gs://${BUCKET}/junit/months/${month}.json" <<< "$INDEXES"; then
        gcloud storage cp "gs://${BUCKET}/junit/months/${month}.json" ../index/
        ADDED+="${month} "
    else
        FULL+=("$month")
    fi
done
if [[ ${#FULL[@]} -gt 0 ]]; then
    # Listed before it is gone over, so that a listing which fails stops here, rather than an
    # index being made of only some of the month.
    LISTING="$(listing "${URL}/")"
    for month in "${FULL[@]}"; do
        # All of the month's days at once, as it is starting to fetch which takes the time. They
        # land in the one directory, as the names of runs differ.
        if grep -q "/${month}-[0-9][0-9]/$" <<< "$LISTING"; then
            mkdir -p "../kept/${month}"
            gcloud storage cp "${URL}/${month}-*/*.json" "../kept/${month}/"
        fi
    done
fi
# Those uploaded now, for the months which they are added to. Those of a month which was fetched
# whole are among what was fetched.
for day in */; do
    day="${day%/}"
    jsons=("${day}"/*.json)
    if [[ ${#jsons[@]} -gt 0 && "$ADDED" == *" ${day:0:7} "* ]]; then
        mkdir -p "../kept/${day}"
        cp "${jsons[@]}" "../kept/${day}/"
    fi
done
python3 "${SOURCE}/index.py" --runs ../kept --kept ../index --out ../months
if compgen -G "../months/*.json" > /dev/null; then
    gcloud storage cp --content-type=application/json --cache-control=no-cache \
        ../months/*.json "gs://${BUCKET}/junit/months/"
fi
summary
exit "$failed"
