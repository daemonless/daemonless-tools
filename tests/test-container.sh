#!/bin/sh
# Container integration test for installed daemonless-tools package.
# Run inside a disposable FreeBSD base-core container via `make test`.
set -eu

if [ "$(sysctl -n security.jail.jailed 2>/dev/null || echo 0)" != "1" ]; then
    echo "test-container.sh modifies /etc/passwd and /etc/group; run inside a container (make test)" >&2
    exit 1
fi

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

# 1. Binary deps: fetch-api must link ONLY to FreeBSD base libs (no /usr/local/lib)
deps=$(ldd /usr/local/libexec/daemonless/fetch-api)
if printf '%s\n' "$deps" | grep -q '=>.*/usr/local/'; then
    fail "fetch-api links against non-base library: $deps"
else
    ok "fetch-api links only to FreeBSD base libraries"
fi

# 2. Compat symlinks resolve and work
[ -L /usr/local/bin/daemonless-cli ] && ok "daemonless-cli compat symlink present" || fail "missing daemonless-cli symlink"
[ -L /usr/local/bin/ports-build ] && ok "ports-build compat symlink present" || fail "missing ports-build symlink"

daemonless banner --plain | grep -q 'freebsd' && ok "daemonless banner --plain works" || fail "banner failed"

# 3. usermod: default 1000:1000, remap to 1234:1234, auto-detect GPU GID, VIDEO_GID override
mkdir -p /config
PUID=1000 PGID=1000 daemonless usermod >/dev/null
[ "$(id -u bsd)" = "1000" ] && [ "$(id -g bsd)" = "1000" ] && ok "usermod default 1000:1000" || fail "usermod default"

fake_dev=$(mktemp -d /tmp/dev-gpu.XXXXXX)
mkdir -p "${fake_dev}/dri" "${fake_dev}/drm"
: > "${fake_dev}/drm/128"
chown root:44 "${fake_dev}/drm/128"
ln -s ../drm/128 "${fake_dev}/dri/renderD128"
DAEMONLESS_DEV_DIR="${fake_dev}" env -u VIDEO_GID PUID=1234 PGID=1234 daemonless usermod >/dev/null
[ "$(id -u bsd)" = "1234" ] && [ "$(id -g bsd)" = "1234" ] && ok "usermod remapped to 1234:1234" || fail "usermod remap"
id -G bsd | tr ' ' '\n' | grep -qx '44' && ok "usermod auto-detected renderD128 gid=44 without VIDEO_GID" || fail "usermod auto-detect gid=44"
[ "$(stat -f '%u:%g' /config)" = "1234:1234" ] && ok "usermod chowned /config" || fail "usermod chown /config"
rm -rf "${fake_dev}"

PUID=1234 PGID=1234 VIDEO_GID=992 daemonless usermod >/dev/null
id -G bsd | tr ' ' '\n' | grep -qx '992' && ok "usermod explicit VIDEO_GID=992 override works" || fail "usermod VIDEO_GID=992"

# 4. cli --install via both daemonless cli and legacy daemonless-cli
daemonless-cli --install jq
[ -L /usr/local/daemonless/bin/jq ] && ok "daemonless-cli --install jq works" || fail "daemonless-cli --install jq"

daemonless cli --install env
[ -L /usr/local/daemonless/bin/env ] && ok "daemonless cli --install env works" || fail "daemonless cli --install env"

# 5. Live fetch check inside container
lim=$(daemonless fetch --jq '.resources.core.limit' https://api.github.com/rate_limit)
[ "$lim" = "60" ] && ok "daemonless fetch works inside base-core (limit=60)" || fail "fetch inside container limit=$lim"

printf '\nContainer tests: %d passed, %d failed\n' "$PASS" "$FAIL"
[ "$FAIL" -eq 0 ]
