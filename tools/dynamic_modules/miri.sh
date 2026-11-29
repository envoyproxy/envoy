#!/usr/bin/env bash
# Runs the Rust SDK unit tests under Miri, with its default Stacked Borrows model.
# Arguments are passed to `cargo miri test`, for example a test name filter.

set -euo pipefail

# The same date as the rustfmt pin in MODULE.bazel.
TOOLCHAIN="nightly-2026-10-01"

cd "$(dirname "${BASH_SOURCE[0]}")/../.."

rustup toolchain install "${TOOLCHAIN}" --no-self-update --profile minimal \
    --component miri --component rust-src

cargo "+${TOOLCHAIN}" miri test --locked -p envoy-proxy-dynamic-modules-rust-sdk --lib "$@"
