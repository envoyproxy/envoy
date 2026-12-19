#!/usr/bin/env bash

# Run a CI build/test target, e.g. docs, asan.

set -e

# TODO(phlax): Clarify and/or integrate SRCDIR and ENVOY_SRCDIR
export SRCDIR="${SRCDIR:-$PWD}"
export ENVOY_SRCDIR="${ENVOY_SRCDIR:-$PWD}"

CURRENT_SCRIPT_DIR="$(realpath "$(dirname "${BASH_SOURCE[0]}")")"

CI_TARGET=$1

# TODO(phlax): Remove this once ci lands
if [[ -e repo.bazelrc ]]; then
    cp -a repo.bazelrc user.bazelrc
fi

# Portable realpath alternative since macOS realpath does not support -m.
_realpath() {
    local path="$1"
    if [[ -d "$path" ]]; then
        cd "$path" && pwd
    elif [[ "$path" != /* ]]; then
        echo "${PWD}/${path}"
    else
        echo "$path"
    fi
}

# shellcheck source=ci/build_setup.sh
. "${CURRENT_SCRIPT_DIR}"/build_setup.sh
# shellcheck source=ci/bazel_fun.sh
. "${CURRENT_SCRIPT_DIR}"/bazel_fun.sh

hermetic_git

echo "building for ${ENVOY_BUILD_ARCH}"

cd "${SRCDIR}"

if [[ "${ENVOY_BUILD_ARCH}" == "x86_64" ]]; then
  BUILD_ARCH_DIR="/linux/amd64"
elif [[ "${ENVOY_BUILD_ARCH}" == "aarch64" ]]; then
  BUILD_ARCH_DIR="/linux/arm64"
else
  # Fall back to use the ENVOY_BUILD_ARCH itself.
  BUILD_ARCH_DIR="/linux/${ENVOY_BUILD_ARCH}"
fi

# Settings for the `cto.*` targets (see `compile_time_options` below). Each can be overridden with
# a space-separated list.

# The options every `cto.*` target builds with.
read -ra CTO_OPTIONS <<< "${CTO_OPTIONS:---config=compile-time-options -c fastbuild}"

# The options their test runs add. They build only what the tests depend on. Targets under test/
# that no test uses (benchmark, fuzz and tool binaries) are no longer built with these options,
# only with the defaults by the rest of CI: leaving them out takes about a third off the analysis.
read -ra CTO_TEST_OPTIONS <<< "${CTO_TEST_OPTIONS:---build_tests_only}"

# The tests run by the targets whose option only reaches part of the tree, unless tests are given
# on the command line.

# The wasm engine is exercised by the wasm extensions, and has to link and run with the rest of
# Envoy: the server and the tests that link every extension, the other Rust code (dynamic modules),
# and signal handling.
CTO_WASM_TARGETS_DEFAULT=(
    @envoy//test/common/signal/...
    @envoy//test/config_test/...
    @envoy//test/exe/...
    @envoy//test/extensions/access_loggers/wasm/...
    @envoy//test/extensions/bootstrap/wasm/...
    @envoy//test/extensions/common/wasm/...
    @envoy//test/extensions/dynamic_modules/...
    @envoy//test/extensions/filters/http/wasm/...
    @envoy//test/extensions/filters/network/wasm/...
    @envoy//test/extensions/stats_sinks/wasm/...
    @envoy//test/server/...)
read -ra CTO_WASM_TARGETS <<< "${CTO_WASM_TARGETS:-${CTO_WASM_TARGETS_DEFAULT[*]}}"

# The allocator is only visible through `source/common/memory` and the profiler: the tests run
# with gperftools are the server's (which link and run the binary) and those that observe
# allocation.
CTO_ALLOCATOR_TEST_TARGETS_DEFAULT=(
    @envoy//test/common/memory/...
    @envoy//test/common/stats/...
    @envoy//test/exe/...
    @envoy//test/server/...
    @envoy//test/common/quic/platform:quic_platform_test
    @envoy//test/extensions/access_loggers/stats/...
    @envoy//test/extensions/filters/http/mcp:mcp_json_parser_test
    @envoy//test/integration:stats_integration_test)
read -ra CTO_ALLOCATOR_TEST_TARGETS \
    <<< "${CTO_ALLOCATOR_TEST_TARGETS:-${CTO_ALLOCATOR_TEST_TARGETS_DEFAULT[*]}}"

# Run one `cto.*` subtask. See `compile-time-options` in `.bazelrc`: the non-default build switches
# that can all be set together. Every subtask builds with that config and adds one thing of its own
# that the others do not have, so none of them is a base for the rest: an allocator (jemalloc or
# gperftools), a wasm engine, the admin code disabled, release-mode asserts, or logging disabled.
# `cto.jemalloc` is the only run with jemalloc, the allocator the rest of CI does not use, and runs
# the whole tree, as does `cto.noadmin`. The others run the targets their option can affect.
function cto_subtask() {
    local subtask="$1"
    case "$subtask" in
        # TODO(phlax): remove `cto.base` once the `check-build-cto-jemalloc` run flag has landed. Until
        # then the job is still named, and so called, from the `check-build-cto-base` flag on the
        # target branch.
        cto.jemalloc|cto.base)
            echo "Building and testing with the compile-time-options config and jemalloc: ${TEST_TARGETS[*]}"
            bazel_with_collection \
                test "${BAZEL_BUILD_OPTIONS[@]}" "${CTO_OPTIONS[@]}" "${CTO_TEST_OPTIONS[@]}" \
                --@envoy//bazel:jemalloc=True \
                "${TEST_TARGETS[@]}"
            ;;
        cto.wamr|cto.wasmtime)
            local engine="${subtask#cto.}"
            echo "Testing with wasm engine=${engine}: ${CTO_WASM_TARGETS[*]}"
            bazel_with_collection \
                test "${BAZEL_BUILD_OPTIONS[@]}" "${CTO_OPTIONS[@]}" "${CTO_TEST_OPTIONS[@]}" \
                --@proxy-wasm-cpp-host//bazel:engine="${engine}" \
                "${CTO_WASM_TARGETS[@]}"
            ;;
        cto.gperftools)
            echo "Testing with gperftools: ${CTO_ALLOCATOR_TEST_TARGETS[*]}"
            bazel_with_collection \
                test "${BAZEL_BUILD_OPTIONS[@]}" "${CTO_OPTIONS[@]}" "${CTO_TEST_OPTIONS[@]}" \
                --define tcmalloc=gperftools \
                "${CTO_ALLOCATOR_TEST_TARGETS[@]}"
            ;;
        cto.noadmin)
            echo "Building and testing with admin_functionality disabled: ${TEST_TARGETS[*]}"
            bazel_with_collection \
                test "${BAZEL_BUILD_OPTIONS[@]}" "${CTO_OPTIONS[@]}" "${CTO_TEST_OPTIONS[@]}" \
                --define admin_functionality=disabled \
                "${TEST_TARGETS[@]}"
            ;;
        cto.asserts)
            # "--define log_debug_assert_in_release=enabled" must be tested with a release build, so run only
            # these tests under "-c opt" (which replaces any "-c" in CTO_OPTIONS) to save time in CI.
            bazel_with_collection \
                test "${BAZEL_BUILD_OPTIONS[@]}" "${CTO_OPTIONS[@]}" \
                -c opt \
                @envoy//test/common/common:assert_test \
                @envoy//test/server:server_test
            # "--define log_fast_debug_assert_in_release=enabled" must be tested with a release build, so run only these tests under "-c opt" to save time in CI. This option will test only ASSERT()s without SLOW_ASSERT()s, so additionally disable "--define log_debug_assert_in_release" which compiles in both.
            bazel_with_collection \
                test "${BAZEL_BUILD_OPTIONS[@]}" "${CTO_OPTIONS[@]}" \
                -c opt \
                @envoy//test/common/common:assert_test \
                --define log_fast_debug_assert_in_release=enabled \
                --define log_debug_assert_in_release=disabled
            ;;
        cto.nolog)
            echo "Building binary with logging disabled..."
            bazel build "${BAZEL_BUILD_OPTIONS[@]}" "${CTO_OPTIONS[@]}" \
                --define enable_logging=disabled \
                @envoy//source/exe:envoy-static
            collect_build_profile build
            ;;
        *)
            echo "Unknown compile-time options subtask: ${subtask}" >&2
            exit 1
            ;;
    esac
}

function collect_build_profile() {
    local output_base
    declare -g build_profile_count=${build_profile_count:-1}
    output_base="$(bazel info "${BAZEL_BUILD_OPTIONS[@]}" output_base)"
    mv -f \
       "${output_base}/command.profile.gz" \
       "${ENVOY_BUILD_PROFILE}/${build_profile_count}-$1.profile.gz" \
        || :
    ((build_profile_count++))
}

# The bazel args that sign with the key and passphrase at `ENVOY_SIGNING_{KEY,PASSPHRASE}_PATH` (host
# paths: their bytes never enter the action graph), in `PGP_ARGS`.
function pgp_signing_args() {
    local key_sha256
    if [[ -z "${ENVOY_SIGNING_KEY_PATH}" || -z "${ENVOY_SIGNING_PASSPHRASE_PATH}" ]]; then
        echo "FAIL: ENVOY_SIGNING_KEY_PATH and ENVOY_SIGNING_PASSPHRASE_PATH must be set" >&2
        exit 1
    fi
    key_sha256="$(sha256sum "${ENVOY_SIGNING_KEY_PATH}" | cut -d' ' -f1)"
    PGP_ARGS=(
        "--@envoy_toolshed//pgp:key_path=${ENVOY_SIGNING_KEY_PATH}#sha256=${key_sha256}"
        "--@envoy_toolshed//pgp:passphrase_path=${ENVOY_SIGNING_PASSPHRASE_PATH}"
    )
}

# Audit the signing actions of the aquery (the first arg), with the bazel options given (as built).
function pgp_signing_audit() {
    local audit_json query="$1"
    shift
    echo "Auditing signing actions..."
    audit_json="$(mktemp)"
    bazel aquery \
          "$@" \
          --output=jsonproto --include_artifacts=true \
          "$query" \
          > "${audit_json}"
    # NB: the passphrase is checked via `--forbid-file` (read from disk by the
    # audit tool) so its value never appears in argv here.
    bazel run "${BAZEL_BUILD_OPTIONS[@]}" @envoy_toolshed//pgp/audit:audit -- \
          --forbid-file "${ENVOY_SIGNING_PASSPHRASE_PATH}" \
          --aquery-json "${audit_json}"
    rm -f "${audit_json}"
}

function bazel_with_collection() {
  local failed_logs
  declare -r BAZEL_OUTPUT="${ENVOY_SRCDIR}"/bazel.output.txt
  bazel "$@" | tee "${BAZEL_OUTPUT}"
  declare BAZEL_STATUS="${PIPESTATUS[0]}"
  if [ "${BAZEL_STATUS}" != "0" ]
  then
    if [ -d bazel-testlogs ]
    then
        pushd bazel-testlogs
        failed_logs=$(grep "  /build.*test.log" "${BAZEL_OUTPUT}" | sed -e 's/  \/build.*\/testlogs\/\(.*\)/\1/')
        if [[ -n "${failed_logs}" ]]; then
            while read -r f; do
                cp --parents -f "$f" "${ENVOY_FAILED_TEST_LOGS}"
            done <<< "$failed_logs"
            popd
        fi
    fi
    exit "${BAZEL_STATUS}"
  fi
  collect_build_profile "$1"
}

function cp_binary_for_image_build() {
  local BINARY_TYPE="$1"
  local COMPILE_TYPE="$2"
  local EXE_NAME="$3"

  # TODO(mattklein123): Replace this with caching and a different job which creates images.
  local BASE_TARGET_DIR="${ENVOY_SRCDIR}${BUILD_ARCH_DIR}"
  local TARGET_DIR=build_"${EXE_NAME}"_"${BINARY_TYPE}"
  local FINAL_DELIVERY_DIR="${ENVOY_DELIVERY_DIR}"/"${EXE_NAME}"

  echo "Copying binary for image build..."
  mkdir -p "${BASE_TARGET_DIR}"/"${TARGET_DIR}"
  cp -f "${FINAL_DELIVERY_DIR}"/envoy "${BASE_TARGET_DIR}"/"${TARGET_DIR}"
  if [[ "${COMPILE_TYPE}" == "dbg" || "${COMPILE_TYPE}" == "opt" ]]; then
    cp -f "${FINAL_DELIVERY_DIR}"/envoy.dwp "${BASE_TARGET_DIR}"/"${TARGET_DIR}"
  fi

  # Tools for the tools image. Strip to save size.
  hermetic_strip
  "${STRIP_BIN}" bazel-bin/tools/schema_validator/schema_validator_tool \
    -o "${BASE_TARGET_DIR}"/"${TARGET_DIR}"/schema_validator_tool
  "${STRIP_BIN}" bazel-bin/tools/router_check/router_check_tool \
    -o "${BASE_TARGET_DIR}"/"${TARGET_DIR}"/router_check_tool
  "${STRIP_BIN}" bazel-bin/tools/config_load_check/config_load_check_tool \
    -o "${BASE_TARGET_DIR}"/"${TARGET_DIR}"/config_load_check_tool

  # Copy the su-exec utility binary into the image
  cp -f bazel-bin/external/su-exec+/su-exec "${BASE_TARGET_DIR}"/"${TARGET_DIR}"

  # Stripped binaries for the debug image.
  mkdir -p "${BASE_TARGET_DIR}"/"${TARGET_DIR}"_stripped
  "${STRIP_BIN}" "${FINAL_DELIVERY_DIR}"/envoy -o "${BASE_TARGET_DIR}"/"${TARGET_DIR}"_stripped/envoy

  # only if BUILD_REASON exists (running in AZP)
  if [[ "${BUILD_REASON}" ]]; then
    # Copy for azp which doesn't preserve permissions
    tar czf "${ENVOY_BUILD_DIR}"/"${EXE_NAME}"_binary.tar.gz -C "${BASE_TARGET_DIR}" "${TARGET_DIR}" "${TARGET_DIR}"_stripped

    # Remove binaries to save space
    rm -rf "${BASE_TARGET_DIR:?}"/"${TARGET_DIR}" "${BASE_TARGET_DIR:?}"/"${TARGET_DIR}"_stripped "${FINAL_DELIVERY_DIR:?}"/envoy{,.dwp} \
      bazel-bin/"${ENVOY_BIN}"{,.dwp}
  fi
}

function bazel_binary_build() {
  local BINARY_TYPE="$1"
  if [[ "${BINARY_TYPE}" == "release" ]]; then
    COMPILE_TYPE="opt"
  elif [[ "${BINARY_TYPE}" == "debug" ]]; then
    COMPILE_TYPE="dbg"
  elif [[ "${BINARY_TYPE}" == "sizeopt" ]]; then
    # The COMPILE_TYPE variable is redundant in this case and is only here for
    # readability. It is already set in the .bazelrc config for sizeopt.
    COMPILE_TYPE="opt"
    CONFIG_ARGS=("--config=sizeopt")
  elif [[ "${BINARY_TYPE}" == "fastbuild" ]]; then
    COMPILE_TYPE="fastbuild"
  fi

  local BUILD_TARGET="$2"
  local BUILD_DEBUG_INFORMATION="$3"
  local EXE_NAME="$4"
  local FINAL_DELIVERY_DIR="${ENVOY_DELIVERY_DIR}"/"${EXE_NAME}"
  mkdir -p "${FINAL_DELIVERY_DIR}"

  echo "Building (type=${BINARY_TYPE} target=${BUILD_TARGET} debug=${BUILD_DEBUG_INFORMATION} name=${EXE_NAME})..."
  ENVOY_BIN=$(echo "${BUILD_TARGET}" | sed -e 's#^@\([^/]*\)/#external/\1#;s#^//##;s#:#/#')
  echo "ENVOY_BIN=${ENVOY_BIN}"

  bazel build "${BAZEL_BUILD_OPTIONS[@]}" --remote_download_toplevel -c "${COMPILE_TYPE}" "${BUILD_TARGET}" "${CONFIG_ARGS[@]}"
  collect_build_profile "${BINARY_TYPE}"_build

  # Copy the built envoy binary somewhere that we can access outside of the
  # container.
  cp -f bazel-bin/"${ENVOY_BIN}" "${FINAL_DELIVERY_DIR}"/envoy

  if [[ "${COMPILE_TYPE}" == "dbg" || "${COMPILE_TYPE}" == "opt" ]]; then
    # Generate dwp file for debugging since we used split DWARF to reduce binary
    # size
    bazel build "${BAZEL_BUILD_OPTIONS[@]}" --remote_download_toplevel -c "${COMPILE_TYPE}" "${BUILD_DEBUG_INFORMATION}" "${CONFIG_ARGS[@]}"
    # Copy the debug information
    cp -f bazel-bin/"${ENVOY_BIN}".dwp "${FINAL_DELIVERY_DIR}"/envoy.dwp
  fi

  # Validation tools for the tools image.
  bazel build "${BAZEL_BUILD_OPTIONS[@]}" --remote_download_toplevel -c "${COMPILE_TYPE}" \
    //tools/schema_validator:schema_validator_tool "${CONFIG_ARGS[@]}"
  bazel build "${BAZEL_BUILD_OPTIONS[@]}" --remote_download_toplevel -c "${COMPILE_TYPE}" \
    //tools/router_check:router_check_tool "${CONFIG_ARGS[@]}"
  bazel build "${BAZEL_BUILD_OPTIONS[@]}" --remote_download_toplevel -c "${COMPILE_TYPE}" \
    //tools/config_load_check:config_load_check_tool "${CONFIG_ARGS[@]}"

  bazel build "${BAZEL_BUILD_OPTIONS[@]}" --remote_download_toplevel -c "${COMPILE_TYPE}" @su-exec
  cp_binary_for_image_build "${BINARY_TYPE}" "${COMPILE_TYPE}" "${EXE_NAME}"
}

function bazel_envoy_binary_build() {
  bazel_binary_build "$1" "${ENVOY_BUILD_TARGET}" "${ENVOY_BUILD_DEBUG_INFORMATION}" envoy
}

function bazel_contrib_binary_build() {
  bazel_binary_build "$1" "${ENVOY_CONTRIB_BUILD_TARGET}" "${ENVOY_CONTRIB_BUILD_DEBUG_INFORMATION}" envoy-contrib
}

function bazel_envoy_api_build() {
    echo "Run protoxform test"
    bazel test "${BAZEL_BUILD_OPTIONS[@]}" \
        --//tools/api_proto_plugin:default_type_db_target=//tools/testdata/protoxform:fix_protos \
        --//tools/api_proto_plugin:extra_args=api_version:3.7 \
        //tools/protoprint:protoprint_test
    echo "Testing API review instructions generation..."
    bazel test "${BAZEL_BUILD_OPTIONS[@]}" //tools/api/review_instructions:generate_test
    echo "Validating API structure..."
    bazel run "${BAZEL_BUILD_OPTIONS[@]}" //tools/api:validate_structure "${PWD}/api/envoy"
    echo "Testing API..."
    bazel_with_collection \
        test "${BAZEL_BUILD_OPTIONS[@]}" \
        --remote_download_minimal \
        -c fastbuild \
        @envoy_api//test/... \
        @envoy_api//tools/...
    echo "Building API..."
    bazel build "${BAZEL_BUILD_OPTIONS[@]}" \
        -c fastbuild @envoy_api//envoy/...
}

function bazel_envoy_api_go_build() {
    GO_IMPORT_BASE="github.com/envoyproxy/go-control-plane"
    GO_TARGETS=(@envoy_api//...)
    read -r -a GO_PROTOS <<< "$(\
        bazel query --consistent_labels "${BAZEL_GLOBAL_OPTIONS[@]}" "kind('go_proto_library', ${GO_TARGETS[*]})" \
        | tr '\n' ' ')"
    echo "${GO_PROTOS[@]}" | grep -q envoy_api || echo "No go proto targets found"
    bazel build "${BAZEL_BUILD_OPTIONS[@]}" \
            --@protobuf//bazel/flags:experimental_proto_descriptor_sets_include_source_info=true \
            --remote_download_outputs=all \
            "${GO_PROTOS[@]}"
    rm -rf build_go
    mkdir -p build_go
    echo "Copying go protos -> build_go"
    BAZEL_BIN="$(bazel info "${BAZEL_BUILD_OPTIONS[@]}" bazel-bin)"
    for GO_PROTO in "${GO_PROTOS[@]}"; do
        LABEL_PATH="${GO_PROTO#*//}"
        RULE_DIR="${LABEL_PATH%%:*}"
        PROTO="${LABEL_PATH#*:}"
        REPO_LABEL="${GO_PROTO%%//*}"
        REPO_NAME="${REPO_LABEL#@}"
        REPO_NAME="${REPO_NAME#@}"
        INPUT_DIR="${BAZEL_BIN}/external/${REPO_NAME}/${RULE_DIR}/${PROTO}_/${GO_IMPORT_BASE}/${RULE_DIR}"
        OUTPUT_DIR="build_go/${RULE_DIR}"
        mkdir -p "$OUTPUT_DIR"
        if [[ ! -e "$INPUT_DIR" ]]; then
            echo "Unable to find input ${INPUT_DIR}" >&2
            exit 1
        fi
        # echo "Copying go files ${INPUT_DIR} -> ${OUTPUT_DIR}"
        while read -r GO_FILE; do
            cp -a "$GO_FILE" "$OUTPUT_DIR"
            if [[ "$GO_FILE" = *.validate.go ]]; then
                sed -i '1s;^;//go:build !disable_pgv\n;' "$OUTPUT_DIR/$(basename "$GO_FILE")"
            fi
        done <<< "$(find "$INPUT_DIR" -name "*.go")"
    done
}

# Build the server and tools binaries and run the tests with OpenSSL. `openssl.build` and
# `openssl.test` do one half each.
function build_openssl() {
    BAZEL_BUILD_OPTIONS+=("--config=openssl")
    local -a build_targets=() test_targets=()
    if [[ "$CI_TARGET" != "openssl.test" ]]; then
        build_targets=(
            "${ENVOY_BUILD_TARGET}"
            //tools/schema_validator:schema_validator_tool
            //tools/router_check:router_check_tool
            //tools/config_load_check:config_load_check_tool
            @su-exec)
    fi
    if [[ "$CI_TARGET" != "openssl.build" ]]; then
        # Append OpenSSL compat tests
        test_targets=("//compat/openssl/test/..." "${TEST_TARGETS[@]}")
    fi
    # Nothing built here is published, so the binaries are built in one invocation, with the tests
    # if there are any, and are not downloaded.
    if [[ ${#test_targets[@]} -eq 0 ]]; then
        echo "Building ${build_targets[*]} with OpenSSL..."
        bazel build "${BAZEL_BUILD_OPTIONS[@]}" -c fastbuild --remote_download_minimal \
            -- "${build_targets[@]}"
    else
        echo "Building ${build_targets[*]} and testing ${test_targets[*]} with OpenSSL..."
        bazel test "${BAZEL_BUILD_OPTIONS[@]}" -c fastbuild --remote_download_minimal \
            -- "${build_targets[@]}" "${test_targets[@]}"
    fi
}

# Run a bazel query or cquery (the first argument) on an expression (the second), staying
# quiet on success but surfacing stderr and the exit code on failure, so a broken query fails
# the job instead of silently selecting no tests. The expression is passed in a file, as it
# can list many labels. Prints the matching labels, one per line. cquery leaves out targets
# that are incompatible with the target platform (e.g. Windows-only tests): cquery still
# returns those, and Bazel only skips them for wildcard patterns, not when they are passed
# as explicit labels.
function run_bazel_query() {
    local command="$1" expr="$2" err query_file out rc=0
    local -a output_args=(--output=label)
    if [[ "$command" == "cquery" ]]; then
        output_args=(
            --output=starlark
            --starlark:expr='target.label if "IncompatiblePlatformProvider" not in providers(target) else ""')
    fi
    err="$(mktemp)"
    query_file="$(mktemp)"
    printf '%s\n' "$expr" > "$query_file"
    out="$(bazel "$command" "${BAZEL_QUERY_OPTIONS[@]}" "${output_args[@]}" \
                 --query_file="$query_file" 2>"$err")" || rc=$?
    if [[ $rc -ne 0 ]]; then
        echo "ERROR: bazel ${command} failed (exit ${rc}): ${expr}" >&2
        cat "$err" >&2
    fi
    rm -f "$err" "$query_file"
    printf '%s' "$out" | sed '/^$/d; s|^@@||'
    return "$rc"
}

function build_openssl_test_affected() {
    # Lightweight OpenSSL pre-submit (PRs): run only the tests affected by the PR
    # (via Bazel rdeps). The binary is built by "openssl.build", and the full
    # suite still runs on post-submit via "openssl.test".
    BAZEL_BUILD_OPTIONS+=("--config=openssl")
    BAZEL_QUERY_OPTIONS+=("--config=openssl")

    if [[ "$CI_TARGET" == "openssl.presubmit" ]]; then
        echo "Bazel fastbuild build with OpenSSL..."
        bazel_envoy_binary_build fastbuild
    fi

    # Diff against the merge base to see only the PR's own changes; fall back to
    # the target branch itself when history is too shallow for a merge base.
    local merge_base
    if [[ -n "${CI_TARGET_BRANCH}" ]]; then
        "${GIT_BIN}" fetch origin "${CI_TARGET_BRANCH}" 2>/dev/null || true
        merge_base="$("${GIT_BIN}" merge-base "origin/${CI_TARGET_BRANCH}" HEAD 2>/dev/null || echo "origin/${CI_TARGET_BRANCH}")"
    else
        merge_base="HEAD~1"
    fi

    # A failed diff is fatal: an empty file list would otherwise select no tests
    # and report a green job that tested nothing.
    local changed_files
    if ! changed_files="$("${GIT_BIN}" diff --name-only "$merge_base" HEAD)"; then
        echo "ERROR: unable to diff ${merge_base}..HEAD; cannot determine affected tests." >&2
        return 1
    fi

    # Resolve changed files to Bazel labels, so tests are selected from the real
    # dependency graph rather than by guessing test paths from source paths (the
    # test tree is not a 1:1 mirror of the source tree).
    local -a changed_labels=()
    local global_config_changed=false
    while IFS= read -r file; do
        [[ -z "$file" ]] && continue
        [[ -e "$file" ]] || continue  # skip deleted files; they have no label
        case "$file" in
            # Global/build config: blast radius isn't a per-file query, so defer
            # to the crypto-surface seed below.
            .bazelrc|.bazelversion|MODULE.bazel|MODULE.bazel.lock|bazel/*)
                global_config_changed=true
                ;;
            # Whole package. A root-level file would yield the invalid pattern
            # "//./...", and a .bzl in a non-package dir has no targets to match.
            *BUILD|*BUILD.bazel|*.bzl)
                local dir
                dir="$(dirname "$file")"
                if [[ "$dir" == "." ]]; then
                    global_config_changed=true
                elif bazel query "${BAZEL_QUERY_OPTIONS[@]}" "//${dir}/..." >/dev/null 2>&1; then
                    changed_labels+=("//${dir}/...")
                fi
                ;;
            # Tolerate files Bazel doesn't know about (docs, unwired sources).
            *)
                local label
                label="$(bazel query "${BAZEL_QUERY_OPTIONS[@]}" "$file" 2>/dev/null)" || true
                [[ -n "$label" ]] && changed_labels+=("$label")
                ;;
        esac
    done < <(printf '%s\n' "$changed_files")

    # rdeps universe; its closure already covers the //source/... deps.
    local universe="//test/... + //compat/openssl/test/..."

    # Bazel honors "manual" only when expanding wildcard patterns, and the
    # selection is passed to `bazel test` as explicit labels, so manual tests
    # must be excluded here or they would be forced to run.
    local manual="attr(tags, '[\\[ ]manual[,\\]]', ${universe})"

    # Seeds: the PR's own targets, plus -- for global/build-config changes -- the
    # crypto/TLS surface that differs between OpenSSL and BoringSSL, a full
    # //test/... run being too costly. One query covers both, since
    # rdeps(U, A) + rdeps(U, B) is the same set as rdeps(U, A + B).
    local seed=""
    [[ ${#changed_labels[@]} -gt 0 ]] && seed="set(${changed_labels[*]})"
    if [[ "$global_config_changed" == "true" ]]; then
        echo "Global/build-config change detected; adding OpenSSL crypto-surface tests."
        seed="${seed:+${seed} + }//source/common/tls/... + //source/extensions/transport_sockets/tls/... + //compat/openssl/..."
    fi

    # The tests are selected with query rather than cquery: cquery analyses every
    # target the seed patterns match, manual ones included, and some of those fail
    # analysis outside their own jobs (the release signing targets in //distribution
    # need a key). Query only loads packages. It follows every `select` branch, so it
    # can select a few more tests. cquery then only drops the incompatible tests, from
    # the selected labels.
    # `candidates` and `selected` are assigned after declaring so `set -e` still sees
    # a failing query; `local x="$(false)"` would return 0. sort -u because cquery can
    # emit one label under several configurations.
    local -a test_targets=()
    local target candidates selected openssl_seeds
    # Query sees the defaults of the `//bazel:ssl`/`//bazel:crypto` label flags (BoringSSL),
    # not the OpenSSL libraries `--config=openssl` sets them to, so it can't reach the tests
    # through them. A seed in the OpenSSL libraries' dependencies also seeds the flags, which
    # selects the tests that cquery reached through them.
    if [[ -n "$seed" ]]; then
        openssl_seeds="$(run_bazel_query query "(${seed}) intersect deps(//compat/openssl:ssl + //compat/openssl:crypto)")"
        if [[ -n "$openssl_seeds" ]]; then
            echo "OpenSSL library change detected; adding the tests of //bazel:ssl and //bazel:crypto."
            seed="${seed} + //bazel:ssl + //bazel:crypto"
        fi
    fi
    if [[ -n "$seed" ]]; then
        candidates="$(run_bazel_query query "kind(test, rdeps(${universe}, ${seed})) except ${manual}")"
        if [[ -n "$candidates" ]]; then
            selected="$(run_bazel_query cquery "set(${candidates//$'\n'/ })")"
            while IFS= read -r target; do
                [[ -n "$target" ]] && test_targets+=("$target")
            done < <(printf '%s\n' "$selected" | sort -u)
        fi
    fi

    if [[ ${#test_targets[@]} -eq 0 ]]; then
        echo "No affected test targets found, skipping tests."
        return
    fi

    echo "Testing affected targets with OpenSSL (${#test_targets[@]} targets):"
    printf '  %s\n' "${test_targets[@]}"
    # --keep_going so one broken target can't abort the whole run.
    bazel test "${BAZEL_BUILD_OPTIONS[@]}" -c fastbuild --keep_going "${test_targets[@]}"
}

shift

DEPENDENCY_ARGS=()

if [[ "$CI_TARGET" =~ bazel.* ]]; then
    ORIG_CI_TARGET="$CI_TARGET"
    CI_TARGET="$(echo "${CI_TARGET}" | cut -d. -f2-)"
    echo "Using \`${ORIG_CI_TARGET}\` is deprecated, please use \`${CI_TARGET}\`"
fi

if [[ "${CI_TARGET}" == "deps.update" || "${CI_TARGET}" == "registry" ]]; then
    DEPENDENCY_ARGS=("$@")
    set --
fi

if [[ $# -ge 1 ]]; then
  COVERAGE_TEST_TARGETS=("$@")
  TEST_TARGETS=("$@")
else
  COVERAGE_TEST_TARGETS=("//test/...")
  if [[ "${CI_TARGET}" == "release" || "${CI_TARGET}" == "release.test_only" ]]; then
    COVERAGE_TEST_TARGETS=(
        "${COVERAGE_TEST_TARGETS[@]}"
        # We test contrib on release only.
        "//contrib/..."
        # Check ABI callback function visibility on llvm x64
        //test/extensions/dynamic_modules:abi_exports_test
    )
  elif [[ "${CI_TARGET}" == "gcc" || "${CI_TARGET}" == "gcc.test" ]]; then
    COVERAGE_TEST_TARGETS=(
        "${COVERAGE_TEST_TARGETS[@]}"
        # Check ABI callback function visibility with gcc
        //test/extensions/dynamic_modules:abi_exports_test
    )
  elif [[ "${CI_TARGET}" == "msan" ]]; then
    COVERAGE_TEST_TARGETS=("${COVERAGE_TEST_TARGETS[@]}" "-//test/extensions/...")
  fi
  TEST_TARGETS=("${COVERAGE_TEST_TARGETS[@]}")
fi

case $CI_TARGET in
    api)
        bazel_envoy_api_build
        if [[ -n "$ENVOY_API_ONLY" ]]; then
            exit 0
        fi
        bazel_envoy_api_go_build
        ;;

    api.go)
        bazel_envoy_api_go_build
        ;;

    api_compat)
        echo "Checking API for breaking changes to protobuf backwards compatibility..."
        BASE_BRANCH_REF=$("${ENVOY_SRCDIR}"/tools/git/last_github_commit.sh)
        COMMIT_TITLE=$("${GIT_BIN}" log -n 1 --pretty='format:%C(auto)%h (%s, %ad)' \
            "${BASE_BRANCH_REF}")
        echo -e "\tUsing base commit ${COMMIT_TITLE}"
        # BAZEL_BUILD_OPTIONS needed for setting the repository_cache param.
        bazel run "${BAZEL_BUILD_OPTIONS[@]}" \
              //tools/api_proto_breaking_change_detector:detector_ci \
              "${BASE_BRANCH_REF}"
        ;;

    asan)
        echo "bazel ASAN/UBSAN debug build with tests"
        echo "Building and testing envoy tests ${TEST_TARGETS[*]}"
        bazel_with_collection test \
            --config=asan \
            "${BAZEL_BUILD_OPTIONS[@]}" \
            "${TEST_TARGETS[@]}"
        # TODO(mattklein123): This part of the test is now flaky in CI and it's unclear why, possibly
        # due to sandboxing issue. Debug and enable it again.
        # if [ "${CI_SKIP_INTEGRATION_TEST_TRAFFIC_TAPPING}" != "1" ] ; then
        # Also validate that integration test traffic tapping (useful when debugging etc.)
        # works. This requires that we set TAP_PATH. We do this under bazel.asan to
        # ensure a debug build in CI.
        # echo "Validating integration test traffic tapping..."
        # bazel_with_collection test "${BAZEL_BUILD_OPTIONS[@]}" \
            #   --run_under=@envoy//bazel/tests:verify_tap_test.sh \
            #   //test/extensions/transport_sockets/tls/integration:ssl_integration_test
        # fi
        ;;

    deflake)
        ENVOY_DEFLAKE_RUNS=${ENVOY_DEFLAKE_RUNS:-1000}
        if [[ -z "$ENVOY_DEFLAKE_TARGET" || -z "$ENVOY_DEFLAKE_TEST" ]]; then
            echo "Both ENVOY_DEFLAKE_TARGET and ENVOY_DEFLAKE_TEST must be set to use deflake" >&2
            exit 1
        fi
        _BAZEL_ARGS=(
            "$ENVOY_DEFLAKE_TARGET"
            "${BAZEL_BUILD_OPTIONS[@]}"
            --test_arg=--gtest_filter="$ENVOY_DEFLAKE_TEST"
            --runs_per_test="${ENVOY_DEFLAKE_RUNS}"
            --cache_test_results=no)
        # The extra arguments are passed on to the child of a death test, which rejects them.
        if [[ "${ENVOY_DEFLAKE_TRACE:-true}" != "false" ]]; then
            _BAZEL_ARGS+=(--test_arg=-- --test_arg="-l trace")
        fi
        if [[ -n "$ENVOY_DEFLAKE_JOBS" ]]; then
            _BAZEL_ARGS+=(--jobs="$ENVOY_DEFLAKE_JOBS")
        fi
        echo "Deflake args: " >&2
        echo "  ${_BAZEL_ARGS[*]}" >&2
        echo "" >&2
        bazel test "${_BAZEL_ARGS[@]}"
        ;;

    format-api|check_and_fix_proto_format)
        echo "Check and fix proto format ..."
        "${ENVOY_SRCDIR}/ci/check_and_fix_format.sh"
        ;;

    check_proto_format)
        echo "Check proto format ..."
        "${ENVOY_SRCDIR}/tools/proto_format/proto_format.sh" check
        ;;

    clang-tidy)
        export CLANG_TIDY_FIX_DIFF="${ENVOY_TEST_TMPDIR}/lint-fixes/clang-tidy-fixed.diff"
        export FIX_YAML="${ENVOY_TEST_TMPDIR}/lint-fixes/clang-tidy-fixes.yaml"
        export CLANG_TIDY_APPLY_FIXES=1
        mkdir -p "${ENVOY_TEST_TMPDIR}/lint-fixes"
        if [[ $# -ge 1 ]]; then
            CLANG_TIDY_TARGETS=("$@")
        elif [[ -n "${CLANG_TIDY_TARGETS[*]}" ]]; then
            read -ra CLANG_TIDY_TARGETS <<< "${CLANG_TIDY_TARGETS[*]}"
        else
            CLANG_TIDY_TARGETS=(
                //contrib/...
                //source/...
                //test/...
                @envoy_api//...)
        fi
        echo "Running clang-tidy on ${CLANG_TIDY_TARGETS[*]}"
        bazel build \
              "${BAZEL_BUILD_OPTIONS[@]}" \
              --config=clang-tidy \
              "${CLANG_TIDY_TARGETS[@]}"
        echo "Collecting clang-tidy fixes into ${ENVOY_SRCDIR}/clang-tidy-fixes.yaml"
        bazel run \
              "${BAZEL_BUILD_OPTIONS[@]}" \
              //tools/clang-tidy:collect_fixes \
              -- \
              --repository="envoy" \
              --output="${ENVOY_SRCDIR}/clang-tidy-fixes.yaml" \
              "${CLANG_TIDY_TARGETS[@]}"
        ;;

    bpf)
        # Tests that load eBPF programs. They are tagged `manual`, as they need a container with the
        # privileges: `ENVOY_DOCKER_BPF=1 ./ci/run_envoy_docker.sh ./ci/do_ci.sh bpf`
        #
        # Remote execution doesn't allow `CAP_BPF`, so the tests run here, and only the build is
        # remote. Its options are those of the release tests, to share their cache.
        bazel_with_collection test \
            "${BAZEL_BUILD_OPTIONS[@]}" \
            --stripopt=--strip-all \
            -c opt \
            --strategy=TestRunner=local \
            --test_env=ENVOY_BPF_REQUIRED=1 \
            --test_env=ENVOY_TEST_BPFFS=/bpffs \
            //test/common/bpf:bpf_environment_test
        ;;

    clean|expunge)
        if [[ "$CI_TARGET" == "expunge" ]]; then
            CLEAN_ARGS+=(--expunge)
        fi
        bazel clean "${BAZEL_GLOBAL_OPTIONS[@]}" "${CLEAN_ARGS[@]}"
        ;;

    compile_time_options|cto*)
        TEST_TARGETS=("${TEST_TARGETS[@]/#\/\//@envoy\/\/}")
        if [[ $# -ge 1 ]]; then
            # Tests given on the command line replace the lists of the subtasks that have one.
            CTO_WASM_TARGETS=("${TEST_TARGETS[@]}")
            CTO_ALLOCATOR_TEST_TARGETS=("${TEST_TARGETS[@]}")
        fi
        case "$CI_TARGET" in
            compile_time_options|cto|cto.all)
                for subtask in cto.asserts cto.gperftools cto.jemalloc cto.noadmin cto.nolog cto.wamr cto.wasmtime; do
                    cto_subtask "$subtask"
                done
                ;;
            *)
                cto_subtask "$CI_TARGET"
                ;;
        esac
        ;;

    config)
        pushd "$ENVOY_DOCS_PATH"
        if [[ -z "$ENVOY_SKIP_CONFIGS_STATIC" ]]; then
            echo "running static config validation"
            bazel run "${BAZEL_BUILD_OPTIONS[@]}" @envoy//test/config_test:static_config_validation
        fi
        ENVOY_CONFIG_CONTRIB_LIB="${ENVOY_CONFIG_CONTRIB_LIB:-@envoy//contrib:contrib_test_lib}"
        ENVOY_CONFIGS_CORE="${ENVOY_CONFIGS_CORE:-//test/config:configs}"
        ENVOY_CONFIGS_CONTRIB="${ENVOY_CONFIGS_CONTRIB:-//test/config:contrib_configs}"
        if [[ -z "$ENVOY_SKIP_CORE_CONFIGS" ]]; then
            echo "validating core configs..."
            bazel test "${BAZEL_BUILD_OPTIONS[@]}" \
                  @envoy//test/config_test \
                  --@envoy//test/config_test:configs="$ENVOY_CONFIGS_CORE"
        fi
        if [[ -z "$ENVOY_SKIP_CONTRIB_CONFIGS" ]]; then
             echo "validating contrib configs..."
             bazel test "${BAZEL_BUILD_OPTIONS[@]}" \
                   @envoy//test/config_test \
                   --@envoy//test/config_test:configs="$ENVOY_CONFIGS_CONTRIB" \
                   --@envoy//test/config_test:test_lib="$ENVOY_CONFIG_CONTRIB_LIB"
        fi
        popd
        ;;

    # `fuzz_coverage` is the previous name of `coverage.fuzz`, and is what CI still asks for: its
    # workflows run from main for every branch. CI can switch to `coverage.fuzz` once all the
    # supported release branches accept it, and `fuzz_coverage` can then be removed here.
    coverage|coverage.fuzz|fuzz_coverage)
        echo "${CI_TARGET} build with tests ${COVERAGE_TEST_TARGETS[*]}"
        if [[ "$CI_TARGET" != "coverage" ]]; then
            export FUZZ_COVERAGE=true
        fi
        export BAZEL_GRPC_LOG="${ENVOY_BUILD_DIR}/grpc.log"
        "${ENVOY_SRCDIR}/test/run_envoy_bazel_coverage.sh" \
            "${COVERAGE_TEST_TARGETS[@]}"
        collect_build_profile coverage
        ;;

    cpu-detection)
        # this can be removed once the expectation is that the integration test
        # is present
        if [[ ! -f "test/server/cgroup_cpu_simple_integration_test.cc" ]]; then
            echo "CPU detection skipped, no integration test available"
            exit 0
        fi
        bazel test \
              "${BAZEL_BUILD_OPTIONS[@]}" \
              //test/server:cgroup_cpu_simple_integration_test
        ;;

    debug|debug.test|debug.server)
        if [[ "$CI_TARGET" != "debug.server" ]]; then
            echo "Testing ${TEST_TARGETS[*]}"
            # Make sure that there are no regressions to building Envoy with autolink disabled.
            EXTRA_OPTIONS=(
                "--define" "library_autolink=disabled")
            bazel test "${BAZEL_BUILD_OPTIONS[@]}" \
                  "${EXTRA_OPTIONS[@]}" \
                  -c dbg \
                  "${TEST_TARGETS[@]}"
        fi
        if [[ "$CI_TARGET" != "debug.test" ]]; then
            echo "bazel debug build..."
            bazel_envoy_binary_build debug
        fi
        ;;

    deps)
        echo "dependency metadata ordering..."
        bazel test "${BAZEL_BUILD_OPTIONS[@]}" \
              //tools/dependency:deps_order_test
        echo "dependency validate_reachability_test..."
        bazel test "${BAZEL_BUILD_OPTIONS[@]}" \
              //tools/dependency:validate_reachability_test
        echo "dependency SBOM..."
        bazel test "${BAZEL_BUILD_OPTIONS[@]}" \
              //tools/dependency:sbom_test
        echo "dependency graph structure..."
        hermetic_jq
        "${ENVOY_SRCDIR}/tools/dependency/validate_graph_structure.sh"
        echo "Check bazel registry ..."
        registry_check
        echo "Check bazel lockfiles ..."
        lockfiles_check
        echo "Check dependency release dates/releases ..."
        bazel test "${BAZEL_BUILD_OPTIONS[@]}" \
              //tools/dependency:check_dependencies_test
        bazel run "${BAZEL_BUILD_OPTIONS[@]}" //tools/dependency:check \
              -- -v warn \
                 -c release_dates releases
        echo "Check dependabot ..."
        bazel run "${BAZEL_BUILD_OPTIONS[@]}" \
              //tools/dependency:dependatool
        # Disable this pending resolution to https://github.com/envoyproxy/envoy/issues/30286
        # Run pip requirements tests
        # echo "Check pip requirements ..."
        # bazel test "${BAZEL_BUILD_OPTIONS[@]}" \
        #       //tools/base:requirements_test
        ;;

    deps.report)
        deps_report
        ;;

    deps.update)
        if [[ ${#DEPENDENCY_ARGS[@]} -lt 1 ]]; then
            echo "Usage: ci/do_ci.sh deps.update <name[=version]>..." >&2
            exit 1
        fi
        deps_update "${DEPENDENCY_ARGS[@]}"
        ;;

    dev|dev.test|dev.server)
        # This doesn't go into CI but is available for developer convenience.
        # TODO(wbpcode): run the tests before the binary build, as `debug` and `release` do, so
        # test failures are reported before the slower binary link.
        if [[ "$CI_TARGET" != "dev.test" ]]; then
            echo "bazel fastbuild build..."
            bazel_envoy_binary_build fastbuild
        fi
        if [[ "$CI_TARGET" != "dev.server" ]]; then
            echo "Testing ${TEST_TARGETS[*]}"
            bazel test "${BAZEL_BUILD_OPTIONS[@]}" \
                  -c fastbuild "${TEST_TARGETS[@]}"
        fi
        ;;

    dev.contrib|dev.contrib.test|dev.contrib.server)
        # This doesn't go into CI but is available for developer convenience.
        # TODO(wbpcode): run the tests before the binary build, as `debug` and `release` do, so
        # test failures are reported before the slower binary link.
        if [[ "$CI_TARGET" != "dev.contrib.test" ]]; then
            echo "bazel fastbuild build with contrib extensions..."
            bazel_contrib_binary_build fastbuild
        fi
        if [[ "$CI_TARGET" != "dev.contrib.server" ]]; then
            echo "Testing ${TEST_TARGETS[*]}"
            bazel test "${BAZEL_BUILD_OPTIONS[@]}" \
                  -c fastbuild \
                  "${TEST_TARGETS[@]}"
        fi
        ;;

    dockerhub-publish)
        bazel run "${BAZEL_BUILD_OPTIONS[@]}" \
              //tools/distribution:update_dockerhub_repository
        ;;

    dockerhub-readme)
        bazel build "${BAZEL_BUILD_OPTIONS[@]}" \
              --remote_download_toplevel \
              //distribution/dockerhub:readme
        cat bazel-bin/distribution/dockerhub/readme.md
        ;;

    docs)
        echo "generating docs..."
        # Build docs.
        [[ -z "${DOCS_OUTPUT_DIR}" ]] && DOCS_OUTPUT_DIR=generated/docs
        DOCS_OUTPUT_DIR="$(_realpath "$DOCS_OUTPUT_DIR")"
        rm -rf "${DOCS_OUTPUT_DIR:?}"/*
        mkdir -p "${DOCS_OUTPUT_DIR}"
        pushd "$ENVOY_DOCS_PATH"
        if [[ -n "${CI_TARGET_BRANCH}" ]] || [[ -n "${SPHINX_QUIET}" ]]; then
            BAZEL_BUILD_OPTIONS+=("--//:sphinx_args=-q")
        fi
        if [[ -n "${DOCS_BUILD_RST}" ]]; then
            bazel "${BAZEL_STARTUP_OPTIONS[@]}" build "${BAZEL_BUILD_OPTIONS[@]}" //:rst
            cp bazel-bin/docs/rst.tar.gz "$DOCS_OUTPUT_DIR"/envoy-docs-rst.tar.gz
            exit 0
        fi
        DOCS_TARGET=//:html
        # The sha is given for what is published, and not for a PR: the docs are rebuilt
        # whenever it changes.
        if [[ -n "${BUILD_DOCS_SHA}" ]]; then
            BAZEL_BUILD_OPTIONS+=("--@envoy-docs//:build_sha=${BUILD_DOCS_SHA}")
        fi
        if [[ -n "${DOCS_BUILD_RELEASE}" ]]; then
            DOCS_TARGET=//:html_release
            BAZEL_BUILD_OPTIONS+=("--@envoy-docs//:docs_tag=${BUILD_DOCS_TAG}")
        fi
        bazel "${BAZEL_STARTUP_OPTIONS[@]}" run \
              "${BAZEL_BUILD_OPTIONS[@]}" \
              "--@envoy//tools/tarball:target=${DOCS_TARGET}" \
              @envoy//tools/tarball:unpack \
              "$DOCS_OUTPUT_DIR"
        popd
        ;;

    execution_context)
        # Test the execution_context build setting transition
        # (see bazel/execution_context_transition.bzl)
        bazel_with_collection \
            test "${BAZEL_BUILD_OPTIONS[@]}" \
            -- //test/common/common:execution_context_enabled_test
        ;;

    external)
        echo "Testing external workspace build..."
        pushd "${ENVOY_SRCDIR}/bazel/tests/external"
        bazel build "${BAZEL_BUILD_OPTIONS[@]}" @envoy//source/common/common:assert_lib
        bazel build "${BAZEL_BUILD_OPTIONS[@]}" @envoy-docs
        bazel test "${BAZEL_BUILD_OPTIONS[@]}" //...
        popd
        ;;

    fix_proto_format)
        # proto_format.sh needs to build protobuf.
        "${ENVOY_SRCDIR}/tools/proto_format/proto_format.sh" fix
        ;;

    format)
        "${ENVOY_SRCDIR}/ci/format_pre.sh"
        ;;

    fuzz)
        FUZZ_TEST_TARGETS=("$(bazel query "${BAZEL_GLOBAL_OPTIONS[@]}" "attr('tags','fuzzer',${TEST_TARGETS[*]})")")
        echo "bazel ASAN libFuzzer build with fuzz tests ${FUZZ_TEST_TARGETS[*]}"
        echo "Building envoy fuzzers and executing 100 fuzz iterations..."
        bazel_with_collection \
            test "${BAZEL_BUILD_OPTIONS[@]}" \
            --config=asan-fuzzer \
            "${FUZZ_TEST_TARGETS[@]}" \
            --test_arg="-runs=10"
        ;;

    gcc|gcc.build|gcc.test)
        # `gcc-ci`: GCC with `-c opt`, as the release build and tests are, without debug info.
        BAZEL_BUILD_OPTIONS+=("--config=gcc-ci")
        echo "gcc toolchain configured: gcc-ci"
        # Nothing built here is published, so the server and tools binaries are built in one
        # invocation, with the tests if there are any, and are not downloaded.
        GCC_BUILD_TARGETS=()
        if [[ "$CI_TARGET" != "gcc.test" ]]; then
            GCC_BUILD_TARGETS=(
                "${ENVOY_BUILD_TARGET}"
                //tools/schema_validator:schema_validator_tool
                //tools/router_check:router_check_tool
                //tools/config_load_check:config_load_check_tool
                @su-exec)
        fi
        if [[ "$CI_TARGET" == "gcc.build" ]]; then
            echo "Building ${GCC_BUILD_TARGETS[*]}"
            bazel build "${BAZEL_BUILD_OPTIONS[@]}" \
                --remote_download_minimal \
                -- "${GCC_BUILD_TARGETS[@]}"
            collect_build_profile build
        else
            echo "Building ${GCC_BUILD_TARGETS[*]} and testing ${TEST_TARGETS[*]}"
            bazel_with_collection \
                test "${BAZEL_BUILD_OPTIONS[@]}" \
                --remote_download_minimal \
                -- "${GCC_BUILD_TARGETS[@]}" "${TEST_TARGETS[@]}"
        fi
        ;;

    info)
        bazel info "${BAZEL_BUILD_OPTIONS[@]}"
        ;;

    lockfiles|lockfiles.regenerate|lockfiles.check)
        if [[ "$CI_TARGET" == "lockfiles.check" ]]; then
            lockfiles_check
        else
            lockfiles_generate
        fi
        ;;

    modules.version)
        module_versions_update
        lockfiles_generate
        ;;

    msan)
        echo "bazel MSAN debug build with tests"
        echo "Building and testing envoy tests ${TEST_TARGETS[*]}"
        # msan must comes as first to win library link order.
        bazel_with_collection \
            test --config=msan \
                "${BAZEL_BUILD_OPTIONS[@]}" \
                -- "${TEST_TARGETS[@]}"
        ;;

    openssl|openssl.build|openssl.test)
        build_openssl
        ;;

    # `openssl.presubmit` also builds the binary. It is what a pull request is asked for until the
    # `check-build-openssl-*` run flags are on its target branch, and can be removed once they are.
    openssl.presubmit|openssl.test_affected)
        build_openssl_test_affected
        ;;

    openssl.asan)
        echo "bazel ASAN/UBSAN build of OpenSSL compat layer tests"
        bazel_with_collection test \
            --config=asan \
            --config=openssl \
            --dynamic_mode=off \
            --copt=-fno-sanitize=function \
            --linkopt=-fno-sanitize=function \
            "${BAZEL_BUILD_OPTIONS[@]}" \
            //compat/openssl/test/...
        ;;

    publish)
        BUILD_SHA="$("${GIT_BIN}" rev-parse HEAD)"
        ENVOY_COMMIT="${ENVOY_COMMIT:-${BUILD_SHA}}"
        ENVOY_REPO="${ENVOY_REPO:-envoyproxy/envoy}"
        VERSION_DEV="$(cut -d- -f2 < VERSION.txt)"
        PUBLISH_ARGS=(
            --publish-commitish="$ENVOY_COMMIT"
            --publish-commit-message
            --publish-assets=/build/release.signed/release.signed.tar.zst)
        if [[ "$VERSION_DEV" == "dev" ]] || [[ -n "$ENVOY_PUBLISH_DRY_RUN" ]]; then
            PUBLISH_ARGS+=(--dry-run)
        fi
        bazel run "${BAZEL_BUILD_OPTIONS[@]}" \
              @envoy_repo//:publish \
              -- --repo="$ENVOY_REPO" \
                 "${PUBLISH_ARGS[@]}"
        ;;

    registry|registry.check)
        if [[ "$CI_TARGET" == "registry.check" ]]; then
            registry_check
            exit 0
        fi
        registry_update "${DEPENDENCY_ARGS[@]}"
        ;;

    # `release.server`: the release binaries and tools (`release.server_only` is the same).
    # `release.publish`: as `release.server`, and the container images and distro packages.
    # `release.multiarch`: as `release.publish`, for each arch (x64 and arm64), from any host.
    release|release.server|release.server_only|release.containers|release.publish|release.multiarch|release.test_only)
        if [[ "$CI_TARGET" == "release" || "$CI_TARGET" == "release.test_only" ]]; then
            # When testing memory consumption, we want to test against exact byte-counts
            # where possible. As these differ between platforms and compile options, we
            # define the 'release' builds as canonical and test them only in CI, so the
            # toolchain is kept consistent. This ifdef is checked in
            # test/common/stats/stat_test_utility.cc when computing
            # Memory::TestUtil::MemoryTest::mode().
            if [[ "${ENVOY_BUILD_ARCH}" == "x86_64" ]]; then
                BAZEL_BUILD_OPTIONS+=("--test_env=ENVOY_MEMORY_TEST_EXACT=true")
            fi
        fi
        # As the binary build package enforces compiler options, adding here to ensure the tests and distribution build
        # reuse settings and any already compiled artefacts, the bundle itself will always be compiled
        # `--stripopt=--strip-all -c opt`
        BAZEL_RELEASE_OPTIONS=(
            --stripopt=--strip-all
            -c opt)
        if [[ "$CI_TARGET" == "release" || "$CI_TARGET" == "release.test_only" ]]; then
            # Run release tests
            echo "Testing with:"
            echo "  targets: ${TEST_TARGETS[*]}"
            echo "  build options: ${BAZEL_BUILD_OPTIONS[*]}"
            echo "  release options:  ${BAZEL_RELEASE_OPTIONS[*]}"
            bazel_with_collection \
                test "${BAZEL_BUILD_OPTIONS[@]}" \
                --remote_download_minimal \
                "${BAZEL_RELEASE_OPTIONS[@]}" \
                "${TEST_TARGETS[@]}"
        fi

        if [[ "$CI_TARGET" == "release.test_only" ]]; then
            exit 0
        fi

        # Compress the debug sections of the released binaries (lld, with the link's cores): the
        # debug binaries, and the debug images built from them, are several times smaller, and
        # quicker to package, upload and push. Only the release links change (not the tests', above).
        # With zlib.
        # TODO(phlax): zstd (smaller, and ~3x faster to compress), which the debug images' gdb
        # (15, Ubuntu 24.04) reads, along with the `.dwp`s (distribution/BUILD).
        BAZEL_RELEASE_OPTIONS+=("--linkopt=-Wl,--compress-debug-sections=zlib")

        RELEASE_IMAGES=(
            envoy envoy-contrib envoy-contrib-debug envoy-contrib-distroless
            envoy-debug envoy-distroless envoy-tools)

        if [[ "$CI_TARGET" == "release.containers" ]]; then
            # Just the container images, for this arch, as OCI tarballs in
            # `<build dir>/envoy/<arch>/build_images`: no release tarball, tools or packages.
            if [[ "${ENVOY_BUILD_ARCH}" == "x86_64" ]]; then
                arch=x64
            else
                arch=arm64
            fi
            oci_arch="${arch/x64/amd64}"
            images_dir="${BUILD_DIR}/envoy/${arch}/build_images"
            rm -rf "$images_dir"
            mkdir -p "$images_dir"
            echo "Building the container images with:"
            echo "  build options: ${BAZEL_BUILD_OPTIONS[*]}"
            echo "  release options:  ${BAZEL_RELEASE_OPTIONS[*]}"
            bazel build "${BAZEL_BUILD_OPTIONS[@]}" "${BAZEL_RELEASE_OPTIONS[@]}" \
                  --remote_download_toplevel \
                  //distribution/docker:images
            for image in "${RELEASE_IMAGES[@]}"; do
                cp -a "bazel-bin/distribution/docker/${image}.tar" "${images_dir}/${image}.${oci_arch}.tar"
            done
            echo "Container images created in ${images_dir}"
            exit 0
        fi

        ENVOY_BINARY_DIR="${ENVOY_BUILD_DIR}/bin"
        if [[ -e "${ENVOY_BINARY_DIR}" ]]; then
            echo "Existing output directory found (${ENVOY_BINARY_DIR}), removing ..."
            rm -rf "${ENVOY_BINARY_DIR}"
        fi
        mkdir -p "$ENVOY_BINARY_DIR"

        # Build
        echo "Building with:"
        echo "  build options: ${BAZEL_BUILD_OPTIONS[*]}"
        echo "  release options:  ${BAZEL_RELEASE_OPTIONS[*]}"
        echo "  binary dir:  ${ENVOY_BINARY_DIR}"

        if [[ "$CI_TARGET" == "release.publish" || "$CI_TARGET" == "release.multiarch" ]]; then
            # Everything published for an arch, in one invocation (`//distribution/publish:publish_<arch>`):
            # the release binaries and tools (as `release.server`), the container images (as
            # `release.containers`), and the distro packages, to
            # `<build dir>/envoy/<arch>/{bin,build_images,packages}`. The binaries of another arch are
            # cross-compiled.
            # `release.multiarch` (`//distribution/publish:publish_multiarch_<arch>`) builds only what
            # the pipeline uses from it: the container images (published), and the packages and the
            # stripped release binaries (signed in this job), not the release tarball or the tools.
            PUBLISH_SET=publish
            if [[ "$CI_TARGET" == "release.multiarch" ]]; then
                PUBLISH_ARCHES=(x64 arm64)
                PUBLISH_SET=publish_multiarch
            elif [[ "${ENVOY_BUILD_ARCH}" == "x86_64" ]]; then
                PUBLISH_ARCHES=(x64)
            else
                PUBLISH_ARCHES=(arm64)
            fi
            PUBLISH_TARGETS=()
            for arch in "${PUBLISH_ARCHES[@]}"; do
                for dir in bin build_images packages; do
                    rm -rf "${BUILD_DIR}/envoy/${arch}/${dir}"
                    mkdir -p "${BUILD_DIR}/envoy/${arch}/${dir}"
                done
                PUBLISH_TARGETS+=("//distribution/publish:${PUBLISH_SET}_${arch}")
            done
            PUBLISH_OPTIONS=()
            if [[ "$CI_TARGET" == "release.multiarch" ]]; then
                # Both arches' actions run on x86_64 workers (`//bazel:multiarch`).
                PUBLISH_OPTIONS+=(--//bazel:multiarch)
            fi
            # `release.multiarch` with a signing key (`ENVOY_SIGNING_KEY_PATH`) also signs the release
            # of both arches (`//distribution:signed`), in the same invocation:
            # the signing inputs are this build's `.deb`/`.changes` files and stripped release binaries.
            SIGNING=
            if [[ "$CI_TARGET" == "release.multiarch" && -n "${ENVOY_SIGNING_KEY_PATH}" ]]; then
                SIGNING=1
                echo "Signing binary packages..."
                pgp_signing_args
                PUBLISH_OPTIONS+=("${PGP_ARGS[@]}")
                for arch in "${PUBLISH_ARCHES[@]}"; do
                    PUBLISH_OPTIONS+=(
                        "--//distribution:${arch}-debs=//distribution/publish:publish_multiarch_${arch}_debs"
                        "--//distribution:${arch}-release=//distribution/publish:publish_multiarch_${arch}_release")
                done
                # The builds of the signing inputs (all unsigned), left out of the audit.
                SIGNING_INPUT_TARGETS=()
                for arch in "${PUBLISH_ARCHES[@]}"; do
                    SIGNING_INPUT_TARGETS+=(
                        "//distribution/publish:publish_multiarch_${arch}"
                        "//distribution/publish:publish_multiarch_${arch}_debs")
                done
                SIGNING_INPUT_TARGETS+=(//tools/dependency:sbom)
                PUBLISH_TARGETS+=(//distribution:signed)
                rm -f "${BUILD_DIR}/envoy/release.signed.tar.zst"
            fi
            # Strip locally: the client downloads the release binaries anyway (the release tarball
            # and the images are built locally), while a remote strip waits on a worker fetching the
            # freshly linked binary (~30s).
            bazel build "${BAZEL_BUILD_OPTIONS[@]}" "${BAZEL_RELEASE_OPTIONS[@]}" \
                  "${PUBLISH_OPTIONS[@]}" \
                  --remote_download_toplevel \
                  --modify_execution_info=CcStrip=+no-remote-exec \
                  "${PUBLISH_TARGETS[@]}"
            # The outputs are large (several GB): hardlink them where they are on the same filesystem
            # (bazel replaces its outputs rather than writing to them), else copy them (dereferenced: some
            # are symlinks, eg those of `arch_files`).
            publish_file () {
                ln -fL "$1" "$2" 2> /dev/null || cp -aL "$1" "$2"
            }
            for arch in "${PUBLISH_ARCHES[@]}"; do
                outputs="bazel-bin/distribution/publish/${PUBLISH_SET}_${arch}"
                arch_dir="${BUILD_DIR}/envoy/${arch}"
                if [[ "$CI_TARGET" != "release.multiarch" ]]; then
                    publish_file "${outputs}/release.tar.zst" "${arch_dir}/bin/release.tar.zst"
                    for tool in config_load_check router_check schema_validator; do
                        publish_file "${outputs}/${tool}_tool" "${arch_dir}/bin/${tool}_tool"
                    done
                fi
                oci_arch="${arch/x64/amd64}"
                for image in "${RELEASE_IMAGES[@]}"; do
                    publish_file "${outputs}/${image}.tar" "${arch_dir}/build_images/${image}.${oci_arch}.tar"
                done
                if [[ "$CI_TARGET" != "release.multiarch" ]]; then
                    publish_file "${outputs}/packages.tar.gz" "${arch_dir}/packages/packages.${arch}.tar.gz"
                fi
                echo "Published ${arch} in ${arch_dir}"
            done
            if [[ -n "$SIGNING" ]]; then
                cp -a bazel-bin/distribution/release.signed.tar.zst "${BUILD_DIR}/envoy/"
                # The signing actions, without the (unsigned) builds of the inputs.
                pgp_signing_audit \
                    "deps(//distribution:signed) except deps(set(${SIGNING_INPUT_TARGETS[*]}))" \
                    "${BAZEL_BUILD_OPTIONS[@]}" "${BAZEL_RELEASE_OPTIONS[@]}" "${PUBLISH_OPTIONS[@]}"
            fi
        else
            # Build release binaries
            bazel build "${BAZEL_BUILD_OPTIONS[@]}" \
                  "${BAZEL_RELEASE_OPTIONS[@]}" \
                  --remote_download_outputs=toplevel \
                  //distribution/binary:release
            # Copy release binaries to binary export directory
            cp -a \
               "bazel-bin/distribution/binary/release.tar.zst" \
               "${ENVOY_BINARY_DIR}/release.tar.zst"
            # Grab the schema_validator_tool
            # TODO(phlax): bundle this with the release when #26390 is resolved
            bazel build "${BAZEL_BUILD_OPTIONS[@]}" "${BAZEL_RELEASE_OPTIONS[@]}" \
                  --remote_download_toplevel \
                  //tools/schema_validator:schema_validator_tool.stripped
            # Copy schema_validator_tool to binary export directory
            cp -a \
               bazel-bin/tools/schema_validator/schema_validator_tool.stripped \
               "${ENVOY_BINARY_DIR}/schema_validator_tool"
            bazel build "${BAZEL_BUILD_OPTIONS[@]}" "${BAZEL_RELEASE_OPTIONS[@]}" \
                  --remote_download_toplevel \
                  //tools/router_check:router_check_tool.stripped
            cp -a \
               bazel-bin/tools/router_check/router_check_tool.stripped \
               "${ENVOY_BINARY_DIR}/router_check_tool"
            bazel build "${BAZEL_BUILD_OPTIONS[@]}" "${BAZEL_RELEASE_OPTIONS[@]}" \
                  --remote_download_toplevel \
                  //tools/config_load_check:config_load_check_tool.stripped
            cp -a \
               bazel-bin/tools/config_load_check/config_load_check_tool.stripped \
               "${ENVOY_BINARY_DIR}/config_load_check_tool"
        fi
        echo "Release files created in ${ENVOY_BINARY_DIR}"
        ;;

    release.server_only.binary)
        echo "bazel release build..."
        bazel_envoy_binary_build release
        ;;

    sizeopt)
        echo "Testing ${TEST_TARGETS[*]}"
        bazel_with_collection \
            test "${BAZEL_BUILD_OPTIONS[@]}" \
            --config=sizeopt \
            "${TEST_TARGETS[@]}"
        echo "bazel size optimized build with tests..."
        bazel_envoy_binary_build sizeopt
        ;;

    sizeopt.server_only)
        echo "bazel size optimized build..."
        bazel_envoy_binary_build sizeopt
        ;;

    tsan)
        echo "bazel TSAN debug build with tests"
        echo "Building and testing envoy tests ${TEST_TARGETS[*]}"
        bazel_with_collection \
            test \
             --config=tsan \
            "${BAZEL_BUILD_OPTIONS[@]}" \
             "${TEST_TARGETS[@]}"
        ;;

    verify_distro)
        if [[ "${ENVOY_BUILD_ARCH}" == "x86_64" ]]; then
            PACKAGE_BUILD=/build/distribution/x64/packages.x64.tar.gz
        else
            PACKAGE_BUILD=/build/distribution/arm64/packages.arm64.tar.gz
        fi
        bazel run "${BAZEL_BUILD_OPTIONS[@]}" \
              //distribution:verify_packages \
              "$PACKAGE_BUILD"
        ;;

    verify-distroless)
        DISTROLESS_TEST_TARGET="${DISTROLESS_TEST_TARGET:-distroless-dev}"
        distroless_user="$(docker inspect --format '{{.Config.User}}' envoyproxy/envoy:"${DISTROLESS_TEST_TARGET}")"
        if [[ "$distroless_user" == 0 ]]; then
            echo "FAIL: Distroless container uses the root user" >&2
            exit 1
        fi
        docker build -f ci/Dockerfile-distroless-testing --target=envoy-distroless -t distroless-testing .
        docker run --rm distroless-testing
        docker build -f ci/Dockerfile-distroless-testing --target=envoy-contrib-distroless -t distroless-contrib-testing .
        docker run --rm distroless-contrib-testing
        ;;

    verify-ubuntu)
        # The entrypoint of the ubuntu images (`distribution/docker/docker-entrypoint.sh`): the user
        # that it runs commands as, and that Envoy can start as it.
        UBUNTU_TEST_TARGET="${UBUNTU_TEST_TARGET:-dev}"
        UBUNTU_TEST_IMAGE="envoyproxy/envoy:${UBUNTU_TEST_TARGET}"
        UBUNTU_TEST_FAILED=()

        verify_ubuntu () {
            # verify_ubuntu <expected output> <docker run args>...
            # The container must both exit successfully and print the expected output.
            local expected="$1" output status=0
            shift
            output="$(docker run --rm "$@" 2>&1)" || status="$?"
            if [[ "$status" -eq 0 && "$output" == *"$expected"* ]]; then
                echo "OK: docker run $*"
            else
                echo "FAIL: docker run $*" >&2
                echo "  expected: ${expected}" >&2
                echo "  exit status: ${status}" >&2
                echo "  output: ${output}" >&2
                UBUNTU_TEST_FAILED+=("$*")
            fi
        }

        # The `envoy` user, by default.
        verify_ubuntu "uid=101(envoy) gid=101(envoy) groups=101(envoy)" \
                      "$UBUNTU_TEST_IMAGE" id
        # With the ids of a host user (eg `-e ENVOY_UID=$(id -u)`): 1000 is the first uid of most
        # hosts, and must not be that of another user of the image.
        verify_ubuntu "uid=1000(envoy) gid=101(envoy) groups=101(envoy)" \
                      -e ENVOY_UID=1000 "$UBUNTU_TEST_IMAGE" id
        verify_ubuntu "uid=1000(envoy) gid=1000(envoy) groups=1000(envoy)" \
                      -e ENVOY_UID=1000 -e ENVOY_GID=1000 "$UBUNTU_TEST_IMAGE" id
        # As root.
        verify_ubuntu "uid=0(root) gid=0(root) groups=0(root)" \
                      -e ENVOY_UID=0 "$UBUNTU_TEST_IMAGE" id
        # As the user of the container, which is not a user of the image.
        verify_ubuntu "uid=1000 gid=1000 groups=1000" \
                      --user 1000:1000 "$UBUNTU_TEST_IMAGE" id
        # Envoy starts with the config of the image, as each of these.
        for args in "" "-e ENVOY_UID=1000 -e ENVOY_GID=1000" "-e ENVOY_UID=0" "--user 1000:1000"; do
            read -ra args <<< "$args"
            verify_ubuntu "configuration '/etc/envoy/envoy.yaml' OK" \
                          "${args[@]}" "$UBUNTU_TEST_IMAGE" --mode validate -c /etc/envoy/envoy.yaml
        done

        if [[ "${#UBUNTU_TEST_FAILED[@]}" -ne 0 ]]; then
            echo "FAIL: ${#UBUNTU_TEST_FAILED[@]} checks of ${UBUNTU_TEST_IMAGE} failed" >&2
            exit 1
        fi
        ;;

    verify_examples)
        pushd "$ENVOY_DOCS_PATH"
        # The examples are run with the images that were built here, which are loaded before this
        # is run. The ids are given to the examples, so that a pass is only cached for these images.
        # An image that Docker does not have is pulled when an example is built, and that is not
        # the one that was built here.
        EXAMPLE_IMAGES=()
        for tag in dev distroless-dev contrib-dev contrib-distroless-dev; do
            if image_id="$(docker inspect --format='{{.Id}}' "envoyproxy/envoy:${tag}" 2> /dev/null)"; then
                EXAMPLE_IMAGES+=("$image_id")
            else
                echo "WARNING: envoyproxy/envoy:${tag} is not loaded, the published image will be used" >&2
                EXAMPLE_IMAGES+=("$tag")
            fi
        done
        EXAMPLE_IMAGE_IDS="$(IFS=,; echo "${EXAMPLE_IMAGES[*]}")"
        bazel test \
              --config=ci \
              --config=examples \
              --@envoy-examples//:envoy-version=dev \
              --@envoy-examples//:envoy-image-id="${EXAMPLE_IMAGE_IDS}" \
              @envoy-examples//:verify_examples
        popd
        ;;

    refresh_compdb)
        if [[ -z "${SKIP_PROTO_FORMAT}" ]]; then
            "${CURRENT_SCRIPT_DIR}/../tools/proto_format/proto_format.sh" fix
        fi

        read -ra ENVOY_GEN_COMPDB_OPTIONS <<< "${ENVOY_GEN_COMPDB_OPTIONS:-}"

        "${CURRENT_SCRIPT_DIR}/../tools/gen_compilation_database.py" \
            "${ENVOY_GEN_COMPDB_OPTIONS[@]}"
        # Kill clangd to reload the compilation database
        pkill clangd || :
        ;;

    pre_refresh_compdb)
        # Ensure that LLVM toolchain is downloaded by using clangd target.
        # This is used during devcontainer bootstrap.
        bazel build @llvm_toolchain//:clangd
        ;;

    *)
        echo "Invalid do_ci.sh target (${CI_TARGET}), see ci/README.md for valid targets."
        exit 1
        ;;
esac
