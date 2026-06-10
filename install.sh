#!/bin/sh
# fans installer — builds from source and installs the daemon.
# Usage: curl -fsSL https://raw.githubusercontent.com/certifiedissuer/fans/main/install.sh | sh
set -e

if [ "$(uname -s)" != "Darwin" ] || [ "$(uname -m)" != "arm64" ]; then
    echo "fans requires an Apple Silicon Mac." >&2
    exit 1
fi

if ! command -v clang >/dev/null 2>&1; then
    echo "clang not found - install the Command Line Tools first:" >&2
    echo "  xcode-select --install" >&2
    exit 1
fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

echo "Downloading fans..."
curl -fsSL https://github.com/certifiedissuer/fans/archive/refs/heads/main.tar.gz |
    tar xz -C "$tmp" --strip-components 1

echo "Building..."
make -C "$tmp" >/dev/null

echo "Installing (needs your password)..."
sudo "$tmp/fans" install
