#!/bin/sh
# Host unit tests for daemonless-tools.
set -eu

ROOT=$(CDPATH='' cd -- "${0%/*}/.." && pwd)
TMP=$(mktemp -d "${TMPDIR:-/tmp}/daemonless-tools-unit.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

DAEMONLESS="${ROOT}/bin/daemonless"
export DAEMONLESS_LIBEXEC="${ROOT}/libexec"

PASS=0
FAIL=0

ok() {
    PASS=$((PASS + 1))
    printf 'ok: %s\n' "$1"
}

fail() {
    FAIL=$((FAIL + 1))
    printf 'FAIL: %s\n' "$1" >&2
}

# 1. Dispatcher help + unknown command
out=$("$DAEMONLESS" --help)
case "$out" in
    *"fetch"*|*"cli"*) ok "dispatcher --help" ;;
    *) fail "dispatcher --help missing commands" ;;
esac

rc=0
"$DAEMONLESS" bogus >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 64 ] && ok "dispatcher rejects unknown command (rc=64)" || fail "dispatcher unknown rc=$rc"

# 2. Banner --off and --plain
out=$("$DAEMONLESS" banner --off)
[ -z "$out" ] && ok "banner --off outputs nothing" || fail "banner --off not empty"

out=$("$DAEMONLESS" banner --plain)
case "$out" in
    *"freebsd"*) ok "banner --plain prints host info" ;;
    *) fail "banner --plain missing freebsd line" ;;
esac

# 3. Healthz fails cleanly when HEALTHCHECK_URL is unset
rc=0
env -u HEALTHCHECK_URL "$DAEMONLESS" healthz >/dev/null 2>&1 || rc=$?
[ "$rc" -ne 0 ] && ok "healthz fails without HEALTHCHECK_URL" || fail "healthz succeeded without URL"

# 4. CLI installer & wrapper (including binary literally named 'cli' and legacy symlink)
mkdir -p "${TMP}/realbin" "${TMP}/wrap"
cat <<'EOF' > "${TMP}/realbin/demo-app"
#!/bin/sh
echo "demo-app:$*"
EOF
cat <<'EOF' > "${TMP}/realbin/cli"
#!/bin/sh
echo "real-cli:$*"
EOF
chmod +x "${TMP}/realbin/demo-app" "${TMP}/realbin/cli"

DAEMONLESS_CLI_DIR="${TMP}/wrap" PATH="${TMP}/realbin:${PATH}" \
    "$DAEMONLESS" cli --install demo-app cli
[ -L "${TMP}/wrap/demo-app" ] && ok "cli --install created demo-app symlink" || fail "missing demo-app symlink"
[ -L "${TMP}/wrap/cli" ] && ok "cli --install created cli symlink" || fail "missing cli symlink"

# Reject reserved names
rc=0
DAEMONLESS_CLI_DIR="${TMP}/wrap" PATH="${TMP}/realbin:${PATH}" \
    "$DAEMONLESS" cli --install daemonless >/dev/null 2>&1 || rc=$?
[ "$rc" -ne 0 ] && ok "cli --install rejects daemonless" || fail "accepted daemonless"

# Run wrapped binaries (non-root runs directly via cli-exec)
out=$(DAEMONLESS_CLI_DIR="${TMP}/wrap" PATH="${TMP}/wrap:${TMP}/realbin:${PATH}" demo-app hi)
[ "$out" = "demo-app:hi" ] && ok "wrapped demo-app executes" || fail "wrapped demo-app got: $out"

out=$(DAEMONLESS_CLI_DIR="${TMP}/wrap" PATH="${TMP}/wrap:${TMP}/realbin:${PATH}" cli hello)
[ "$out" = "real-cli:hello" ] && ok "wrapped binary named 'cli' executes without collision" || fail "wrapped cli got: $out"

# Legacy symlink pointing directly at libexec/cli (same as /usr/local/bin/daemonless-cli)
ln -sf "${ROOT}/libexec/cli" "${TMP}/wrap/legacy-app"
ln -sf "${TMP}/realbin/demo-app" "${TMP}/realbin/legacy-app"
out=$(DAEMONLESS_CLI_DIR="${TMP}/wrap" PATH="${TMP}/wrap:${TMP}/realbin:${PATH}" legacy-app ok)
[ "$out" = "demo-app:ok" ] && ok "legacy symlink to daemonless-cli forwards cleanly" || fail "legacy symlink got: $out"

# 5. fetch input validation (CR/LF in token & URL)
printf 'bad\rtoken\n' > "${TMP}/bad_token"
rc=0
DAEMONLESS_GITHUB_TOKEN_FILE="${TMP}/bad_token" \
    "$DAEMONLESS" fetch https://api.github.com/rate_limit >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 1 ] && ok "fetch rejects CR in github_token" || fail "CR token rc=$rc"

printf 'bad\ninjection' > "${TMP}/bad_token2"
rc=0
DAEMONLESS_GITHUB_TOKEN_FILE="${TMP}/bad_token2" \
    "$DAEMONLESS" fetch https://api.github.com/rate_limit >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 1 ] && ok "fetch rejects LF in github_token" || fail "LF token rc=$rc"

# 5b. fetch-api C unit tests (header parsing + HTTP/1.1 chunked decoding)
cc -O2 -Wall -Wextra -Werror -o "${TMP}/test-fetch-api" "${ROOT}/tests/test-fetch-api.c" -lssl -lcrypto
if "${TMP}/test-fetch-api"; then
    ok "fetch-api C unit tests (hdr_val + decode_chunked)"
else
    fail "fetch-api C unit tests failed"
fi

# 6. Live GitHub API checks (skip if offline)
if [ "${SKIP_NETWORK:-0}" != "1" ]; then
    # Unauthenticated rate_limit -> limit 60
    lim=$(DAEMONLESS_GITHUB_TOKEN_FILE="${TMP}/nonexistent" env -u GITHUB_TOKEN \
        "$DAEMONLESS" fetch --jq '.resources.core.limit' https://api.github.com/rate_limit)
    [ "$lim" = "60" ] && ok "fetch unauthenticated api.github.com/rate_limit -> 60" || fail "unauth limit=$lim"

    # Large cache-busted release JSON (triggers GitHub HTTP/1.1 chunked edge path)
    cb_ok=1
    cb_ts=$(date +%s)
    for cb_i in 1 2 3 4 5; do
        cb_tag=$(DAEMONLESS_GITHUB_TOKEN_FILE="${TMP}/nonexistent" env -u GITHUB_TOKEN \
            "$DAEMONLESS" fetch --jq '.tag_name' \
            "https://api.github.com/repos/grimmory-tools/grimmory/releases/latest?cb=${cb_ts}_${cb_i}" 2>&1) || {
            cb_ok=0
            break
        }
        [ -n "$cb_tag" ] || { cb_ok=0; break; }
    done
    [ "$cb_ok" -eq 1 ] && ok "fetch 5x cache-busted large GitHub release JSON via HTTP/1.1 chunked" \
        || fail "cache-busted large release JSON failed: ${cb_tag:-empty}"

    # Authenticated rate_limit -> limit 5000 (if gh auth token or GITHUB_TOKEN available)
    tok="${GITHUB_TOKEN:-}"
    if [ -z "$tok" ] && command -v gh >/dev/null 2>&1; then
        tok=$(gh auth token 2>/dev/null || true)
    fi
    if [ -n "$tok" ]; then
        printf '%s\n' "$tok" > "${TMP}/good_token"
        lim=$(DAEMONLESS_GITHUB_TOKEN_FILE="${TMP}/good_token" \
            "$DAEMONLESS" fetch --jq '.resources.core.limit' https://api.github.com/rate_limit)
        [ "$lim" = "5000" ] && ok "fetch authenticated api.github.com/rate_limit -> 5000" || fail "auth limit=$lim"
    fi

    # Query string test
    sha=$(DAEMONLESS_GITHUB_TOKEN_FILE="${TMP}/good_token" \
        "$DAEMONLESS" fetch --jq '.[0].sha' 'https://api.github.com/repos/daemonless/dsu/commits?per_page=1')
    [ "${#sha}" -eq 40 ] && ok "fetch preserves query string (?per_page=1)" || fail "query string sha=$sha"

    # Cross-host 302 redirect (api.github.com tarball -> codeload.github.com via /usr/bin/fetch)
    DAEMONLESS_GITHUB_TOKEN_FILE="${TMP}/good_token" \
        "$DAEMONLESS" fetch -o "${TMP}/dsu.tar.gz" https://api.github.com/repos/daemonless/dsu/tarball
    tar -tzf "${TMP}/dsu.tar.gz" | grep -q 'dsu\.c$' && ok "fetch follows 302 tarball to codeload cleanly" || fail "tarball corrupt"

    # Non-API URL delegation with --jq
    ver=$("$DAEMONLESS" fetch --jq '.version' https://registry.npmjs.org/playwright-core/latest)
    [ -n "$ver" ] && ok "fetch delegates non-API URL with --jq (playwright-core=${ver})" || fail "non-API jq empty"

    # 404 diagnostic output
    rc=0
    err=$(DAEMONLESS_GITHUB_TOKEN_FILE="${TMP}/nonexistent" env -u GITHUB_TOKEN \
        "$DAEMONLESS" fetch https://api.github.com/repos/daemonless/does-not-exist-xyz 2>&1) || rc=$?
    if [ "$rc" -eq 1 ] && printf '%s' "$err" | grep -q 'HTTP 404.*token=no'; then
        ok "fetch 404 fails fast with diagnostic"
    else
        fail "fetch 404 rc=$rc err=$err"
    fi

    # --jq returning null fails non-zero
    rc=0
    "$DAEMONLESS" fetch --jq '.no_such_field' https://api.github.com/rate_limit >/dev/null 2>&1 || rc=$?
    [ "$rc" -ne 0 ] && ok "fetch --jq fails on null result" || fail "jq null succeeded"
fi

printf '\nResults: %d passed, %d failed\n' "$PASS" "$FAIL"
[ "$FAIL" -eq 0 ]
