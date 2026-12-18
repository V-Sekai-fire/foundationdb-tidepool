#!/usr/bin/env bash
# The challenge's install.sh: once, as root, on a clean Ubuntu 24.04 c6in.2xlarge.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y --no-install-recommends \
  build-essential cmake ninja-build git curl ca-certificates unzip \
  liburing-dev libssl-dev zlib1g-dev libbz2-dev liblz4-dev \
  python3 pkg-config clang lld mold
# Nix, for the pinned toolchain the tree builds with when the system one is too old.
if ! command -v nix >/dev/null; then
  curl -sL https://nixos.org/nix/install | sh -s -- --no-modify-profile || true
fi
