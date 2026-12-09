#!/usr/bin/env bash

set -e
set -o pipefail

JQ="$1"
VERSIONS="$2"
DEP="$3"

if [[ -z "$DEP" ]]; then
    echo "You must specify what to check version for" >&2
    exit 1
fi

# The path that Bazel gives for a tool from another repository is from the
# execroot, ie `external/<repo>/...`. With `bazel run` this is run in its
# runfiles, where the other repositories are beside this one.
if [[ ! -x "$JQ" && "$JQ" == external/* ]]; then
    JQ="../${JQ#external/}"
fi

"$JQ" -r ".[\"${DEP}\"]" "$VERSIONS"
