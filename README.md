# daemonless-tools

Shared container runtime and build helpers packaged as a FreeBSD `.pkg` for
daemonless OCI base images (`base-core`, `base-exec`, `base`, `base-rcd`).

## Usage

```sh
daemonless fetch [--jq <expr>] [-q] [-o <file>] <url>
daemonless cli --install <name>...
daemonless banner [--mono | --color | --plain | --off]
daemonless usermod
daemonless healthz
daemonless ports-build [--cleanup] <cat/port>[,...] [extra[,...]]
```

Compatibility symlinks are installed for `/usr/local/bin/daemonless-cli` and
`/usr/local/bin/ports-build`.

## Why `fetch-api` is a small C `libssl` binary

- We do not want to install `curl` (~10.6 MiB with dependencies) in every
  daemonless base image.
- FreeBSD base `fetch(1)` / `libfetch` does not support custom HTTP headers
  (`-H`) and only sends `HTTP_AUTH` or `.netrc` credentials after a `401
  Unauthorized` challenge. `api.github.com` never returns `401` on public
  endpoints: it serves unauthenticated `200` responses against the 60 req/hr
  IP limit and then fails with `403 Forbidden`.
- `libexec/fetch-api` links only against FreeBSD base `libssl` and `libcrypto`
  (~15 KiB stripped, zero extra packages), sends `Authorization: Bearer` from
  `/run/secrets/github_token` (or `GITHUB_TOKEN`) strictly to
  `https://api.github.com/`, and hands off all other URLs and cross-host
  redirects to `/usr/bin/fetch` with credentials stripped.

Once FreeBSD upstream adds custom headers or preemptive Bearer auth to
`libfetch`, `daemonless fetch` can delegate straight to `/usr/bin/fetch`
without changing any Containerfiles.

## Build, package, and test

```sh
make
make lint
make test-unit          # host unit tests
make pkg OUTDIR=/tmp    # creates /tmp/daemonless-tools-<ver>.pkg
make test               # builds, packages, installs, and tests inside base-core:15-latest
```
