#!/bin/sh
set -eu

case "$0" in
    */*) SCRIPT_DIR="${0%/*}" ;;
    *) SCRIPT_DIR="." ;;
esac
ROOT=$(CDPATH='' cd -- "${SCRIPT_DIR}/.." && pwd)
OUTDIR="${1:-.}"

IFS= read -r VERSION < "${ROOT}/VERSION" || [ -n "${VERSION:-}" ]
if [ -z "${VERSION:-}" ]; then
    echo "pkg/build.sh: empty VERSION file" >&2
    exit 1
fi
case "${VERSION}" in
    *[!0-9A-Za-z._+,]*)
        echo "pkg/build.sh: invalid version: ${VERSION}" >&2
        exit 1
        ;;
esac

ABI=$(pkg config ABI)
ALTABI=$(pkg config ALTABI)

mkdir -p "${OUTDIR}"
OUTDIR=$(CDPATH='' cd -- "${OUTDIR}" && pwd)

STAGE=$(mktemp -d "${TMPDIR:-/tmp}/daemonless-tools-build.XXXXXX")
trap 'rm -rf "${STAGE}"' EXIT

mkdir -p "${STAGE}/meta" "${STAGE}/root"
make -C "${ROOT}" install DESTDIR="${STAGE}/root" PREFIX=/usr/local >&2

(cd "${STAGE}/root/usr/local" && find . \( -type f -o -type l \) | sed 's|^\./||' | sort) > "${STAGE}/staged.txt"
grep -v '^@' "${ROOT}/pkg/plist" | grep -v '^$' | sort > "${STAGE}/plist.txt"
if [ "$(/sbin/sha256 -q "${STAGE}/staged.txt")" != "$(/sbin/sha256 -q "${STAGE}/plist.txt")" ]; then
    echo "pkg/build.sh: staged files do not match pkg/plist" >&2
    diff -u "${STAGE}/plist.txt" "${STAGE}/staged.txt" >&2 || true
    exit 1
fi

sed \
    -e "s|%%VERSION%%|${VERSION}|g" \
    -e "s|%%ABI%%|${ABI}|g" \
    -e "s|%%ALTABI%%|${ALTABI}|g" \
    "${ROOT}/pkg/+MANIFEST.in" > "${STAGE}/meta/+MANIFEST"

pkg create -m "${STAGE}/meta" -p "${ROOT}/pkg/plist" -r "${STAGE}/root" -o "${OUTDIR}"
echo "${OUTDIR}/daemonless-tools-${VERSION}.pkg"
