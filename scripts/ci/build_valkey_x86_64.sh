#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# build_valkey_x86_64.sh DEST -- on an Apple Silicon macOS runner, build an x86_64 valkey-server and valkey-cli
# into DEST. Homebrew publishes no new Intel bottles, so they come from the upstream source. They run under Rosetta.
set -euo pipefail

DEST="${1:?destination directory}"
VERSION=9.2.2
SHA256=3f9c5968701a17f16497f77396e2d1ea658c65533a455a0584d7d93fb6c072c8

arch -x86_64 /usr/bin/true 2>/dev/null || softwareupdate --install-rosetta --agree-to-license

WORK="$(mktemp -d)"
trap 'rm -rf "${WORK}"' EXIT
curl -fsSL --proto '=https' --retry 3 -o "${WORK}/valkey.tar.gz" \
    "https://github.com/valkey-io/valkey/archive/refs/tags/${VERSION}.tar.gz"
echo "${SHA256}  ${WORK}/valkey.tar.gz" | shasum -a 256 -c -
tar -xzf "${WORK}/valkey.tar.gz" -C "${WORK}"
cd "${WORK}/valkey-${VERSION}"
arch -x86_64 /usr/bin/make -j"$(sysctl -n hw.ncpu)" MALLOC=libc BUILD_TLS=no >"${WORK}/build.log" 2>&1 \
    || { tail -50 "${WORK}/build.log"; exit 1; }
mkdir -p "${DEST}"
cp src/valkey-server src/valkey-cli "${DEST}/"
lipo -info "${DEST}/valkey-server" | grep -q x86_64 || { echo "valkey-server is not x86_64" >&2; exit 1; }
"${DEST}/valkey-server" --version
