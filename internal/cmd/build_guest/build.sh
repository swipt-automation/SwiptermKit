#!/usr/bin/env bash
set -euo pipefail

if [[ $(uname -s)-$(uname -m) == Linux-aarch64 ]]; then
  go run -trimpath ./internal/cmd/build_guest
else
  CGO_ENABLED=0 GOOS=linux GOARCH=arm64 go build -trimpath -o build/build_guest ./internal/cmd/build_guest
  docker run --rm --platform linux/arm64 -w /src \
    -v "$PWD/Guest:/src/Guest" -v "$PWD/build:/src/build" \
    -v swipterm-guest:/tmp/swipterm-guest ubuntu:24.04 bash -ec '
      apt-get update -qq
      apt-get install -y --no-install-recommends ca-certificates gcc libc6-dev clang make xz-utils
      ./build/build_guest
    '
fi
