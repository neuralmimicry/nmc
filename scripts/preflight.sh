#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'USAGE'
Usage: preflight.sh [options]

Run the canonical NMC local/CI verification gate.

Options:
  --ci              CI mode; currently runs the full gate.
  --skip-server     Skip the server build and server authorisation integration test.
  -h, --help        Show this help text.
USAGE
}

log() {
  printf '%s\n' "$*"
}

run() {
  printf '+ '
  printf '%q ' "$@"
  printf '\n'
  "$@"
}

die() {
  printf 'error: %s\n' "$*" >&2
  exit 1
}

CI_MODE=0
SKIP_SERVER=0

while (($#)); do
  case "$1" in
    --ci)
      CI_MODE=1
      ;;
    --skip-server)
      SKIP_SERVER=1
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      die "unknown option: $1"
      ;;
  esac
  shift
done

SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(CDPATH='' cd -- "$SCRIPT_DIR/.." && pwd)
BUILD_VERSION="${NMC_VERSION:-$(bash "$REPO_ROOT/scripts/derive-version.sh" --build-version)}"
BUILD_JOBS="${NMC_BUILD_JOBS:-4}"
[[ "$BUILD_JOBS" =~ ^[1-9][0-9]*$ ]] || die 'NMC_BUILD_JOBS must be a positive integer'
CLIENT_BUILD_DIR="$REPO_ROOT/nmc_client/build"
SERVER_BUILD_DIR="$REPO_ROOT/nmc_server/build"
CLIENT_BIN="$CLIENT_BUILD_DIR/nmc"
SERVER_BIN="$SERVER_BUILD_DIR/nmc_server"

cd "$REPO_ROOT"

log "validating shell scripts"
run bash -n \
  deploy.sh \
  scripts/derive-version.sh \
  scripts/install-common.sh \
  scripts/install-client.sh \
  scripts/install-server.sh \
  scripts/package-release.sh \
  scripts/preflight.sh

log "checking PowerShell packaging script for CI-hostile parameter names"
if grep -nE '^[[:space:]]*\[[^]]+\][[:space:]]*\$Input([,[:space:]]|$)' scripts/package-release.ps1; then
  die "scripts/package-release.ps1 must not declare a parameter named Input; it collides with PowerShell's automatic input variable"
fi

if command -v pwsh >/dev/null 2>&1; then
  log "validating PowerShell packaging script"
  run pwsh -NoLogo -NoProfile -Command \
    '$null = [System.Management.Automation.Language.Parser]::ParseFile("scripts/package-release.ps1", [ref]$null, [ref]$null)'
fi

log "running contract tests"
while IFS= read -r test_file; do
  run python3 "$test_file"
done < <(find tests/contracts -maxdepth 1 -type f -name '*_test.py' | sort)

log "testing independent availability observer"
run node --test tests/functional/availability-watchdog.test.mjs tests/functional/bmc-log-guard.test.mjs tests/functional/product-catalog.test.cjs
log "verifying native Rust BMC observer"
BMC_TARGET_DIR="${CARGO_TARGET_DIR:-$REPO_ROOT/nmc_bmc_observer/target}"
run env CARGO_TARGET_DIR="$BMC_TARGET_DIR" cargo fmt --manifest-path nmc_bmc_observer/Cargo.toml --check
run env CARGO_TARGET_DIR="$BMC_TARGET_DIR" cargo test --release --locked --manifest-path nmc_bmc_observer/Cargo.toml -j 2
run env CARGO_TARGET_DIR="$BMC_TARGET_DIR" cargo build --release --locked --manifest-path nmc_bmc_observer/Cargo.toml -j 2

log "configuring client"
run cmake -S nmc_client -B "$CLIENT_BUILD_DIR" \
  -DCMAKE_BUILD_TYPE=Release \
  -DNMC_CLIENT_VERSION="$BUILD_VERSION"

log "building client"
run cmake --build "$CLIENT_BUILD_DIR" --config Release --parallel "$BUILD_JOBS"

log "smoke testing client version surface"
run "$CLIENT_BIN" version --no-check

log "running functional client integration test"
run env NMC_BIN="$CLIENT_BIN" python3 tests/functional/client_cli_integration_test.py

if (( SKIP_SERVER )); then
  log "skipping server verification"
  exit 0
fi

log "configuring server"
run cmake -S nmc_server -B "$SERVER_BUILD_DIR" \
  -DCMAKE_BUILD_TYPE=Release \
  -DNMC_SERVER_VERSION="$BUILD_VERSION"

log "building server"
run cmake --build "$SERVER_BUILD_DIR" --config Release --parallel "$BUILD_JOBS"

log "running HTTP worker-pool starvation regression test"
run env NMC_SERVER_BIN="$SERVER_BIN" python3 tests/functional/server_concurrency_test.py

log "verifying signed artifact transport through a real HTTP fixture"
ARTIFACT_TEST_DIR=$(mktemp -d)
trap 'rm -rf -- "$ARTIFACT_TEST_DIR"' EXIT
run "${CXX:-c++}" -std=c++17 -Wall -Wextra -Werror -pthread \
  -I "$SERVER_BUILD_DIR/_deps/httplib-src" \
  tests/unit/github_artifact_transport_test.cpp -o "$ARTIFACT_TEST_DIR/github-artifact-transport-test"
run "$ARTIFACT_TEST_DIR/github-artifact-transport-test"

log "verifying Tracey discovery signatures and bearer allowlist (unit)"
run "$SERVER_BUILD_DIR/nmc_tracey_discovery_auth_test"

log "verifying the bounded central-auth cache (unit)"
run "$SERVER_BUILD_DIR/nmc_bounded_lru_cache_test"

log "verifying the planned host maintenance state machine (unit, fakes only)"
run "$SERVER_BUILD_DIR/nmc_host_maintenance_test"

log "verifying the deploy queue: allowlist, requests and run status (unit)"
run "$SERVER_BUILD_DIR/nmc_deploy_runs_test"

log "verifying every API route has an explicit access rule (unit)"
run "$SERVER_BUILD_DIR/nmc_route_access_test"

log "verifying the log line for refused requests (unit)"
run "$SERVER_BUILD_DIR/nmc_refused_request_log_test"

log "verifying what the access log says about a request body (unit)"
run "$SERVER_BUILD_DIR/nmc_request_body_summary_test"

log "verifying which request fields go into the record of a change (unit)"
run "$SERVER_BUILD_DIR/nmc_named_fields_test"

log "verifying the lock on a state file (unit)"
run "$SERVER_BUILD_DIR/nmc_state_file_lock_test"

log "running functional test of a second start and of restarts"
run env NMC_SERVER_BIN="$SERVER_BIN" python3 tests/functional/server_single_start_test.py

log "running functional server authorisation integration test"
run env NMC_SERVER_BIN="$SERVER_BIN" python3 tests/functional/server_authz_integration_test.py

log "running Refiner scale route functional test"
run env NMC_SERVER_BIN="$SERVER_BIN" python3 tests/functional/refiner_scale_test.py

log "running Tracey discovery trust functional test"
run env NMC_SERVER_BIN="$SERVER_BIN" python3 tests/functional/tracey_discovery_security_test.py
run env NMC_SERVER_BIN="$SERVER_BIN" python3 tests/functional/tracey_peer_hint_liveness_test.py

if command -v node >/dev/null 2>&1; then
  log "checking dashboard browser test syntax"
  run node --check tests/functional/dashboard_device_safety_browser_test.mjs
fi

if command -v node >/dev/null 2>&1 \
  && { command -v geckodriver >/dev/null 2>&1 || [[ -x /snap/firefox/current/usr/lib/firefox/geckodriver ]]; } \
  && { command -v firefox >/dev/null 2>&1 || [[ -x /snap/firefox/current/usr/lib/firefox/firefox ]]; }; then
  log "running Continuum dashboard browser safety tests"
  run node tests/functional/dashboard_device_safety_browser_test.mjs
else
  log "skipping dashboard browser tests (Firefox, geckodriver and Node.js are required)"
fi

log "running vcluster safety functional test"
run env NMC_SERVER_BIN="$SERVER_BIN" python3 tests/functional/vcluster_safety_test.py

if (( CI_MODE )); then
  log "ci preflight completed"
else
  log "preflight completed"
fi
