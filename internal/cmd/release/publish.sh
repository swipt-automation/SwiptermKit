#!/usr/bin/env bash
set -euo pipefail

if [[ -n $(git status --porcelain) ]]; then
  echo "Commit changes before releasing SwiptermKit" >&2
  exit 1
fi

commit=$(git rev-parse HEAD)
stage="$PWD/build/release"
tool="$stage/release"
plan="$stage/plan"
bindings=Frameworks/Sources/LibSwipterm/Bindings.swift

if [[ -f $plan ]]; then
  read -r prepared version guest binary < "$plan"
fi

if [[ $1 == release_upload ]]; then
  if [[ ! -f $plan ]]; then
    echo "Run make release_build before uploading" >&2
    exit 1
  fi
  if [[ $prepared != "$commit" || (-n ${VERSION:-} && $VERSION != "$version") ]]; then
    echo "Prepared SwiptermKit $version is for $prepared. Run make release_build for this release" >&2
    exit 1
  fi
  ref="refs/tags/$version"
  remote=$(git ls-remote --refs origin "$ref")
  if [[ -n $remote ]]; then
    git fetch --no-tags origin "$ref:$ref"
  fi
  existing_tree=
  if git show-ref --verify --quiet "$ref"; then
    if [[ $(git show -s --format=%P "$ref") != "$commit" ]]; then
      echo "$version already tags a different package" >&2
      exit 1
    fi
    existing_tree=$(git rev-parse "$ref^{tree}")
  fi

  "$tool" upload "$guest" "$binary"
  index=$(mktemp -d "$stage/index.XXXXXX")
  trap 'rm -rf "$index"' EXIT
  export GIT_INDEX_FILE="$index/index"
  git read-tree "$commit"
  # SwiftPM clones the submodules of a package along with it.
  git config --file .gitmodules --get-regexp '\.path$' | cut -d ' ' -f 2 | xargs git rm --quiet --cached .gitmodules
  git --work-tree="$stage" add --force Package.swift "$bindings"
  git diff --cached -- Package.swift
  tree=$(git write-tree)

  if [[ -z $existing_tree ]]; then
    package=$(git commit-tree "$tree" -p "$commit" -m "Release SwiptermKit $version")
    git tag "$version" "$package"
  elif [[ $existing_tree != "$tree" ]]; then
    echo "$version already tags a different package" >&2
    exit 1
  fi
  if [[ -z $remote ]]; then
    git push origin "$ref"
  fi
  "$tool" publish "$version" "$binary"
  touch "$stage/published"
  exit 0
fi

if [[ $1 == release_build && -f $plan && ! -f $stage/published && $prepared == "$commit" && ${VERSION:-$version} == "$version" ]]; then
  echo "Resuming SwiptermKit $version ($binary)"
  exit 0
fi

mkdir -p "$stage"
go build -o "$tool" ./internal/cmd/release
work=$(mktemp -d "$stage/build.XXXXXX")
trap 'rm -rf "$work"' EXIT
if [[ $1 == release_build || -z ${GUEST_TAG:-} ]]; then
  resolved=$("$tool" resolve "${VERSION:-}")
  while IFS= read -r setting; do
    declare "$setting"
  done <<< "$resolved"
fi

if [[ ${GUEST_EXISTS:-false} == false && ! -d $stage/$GUEST_TAG ]]; then
  if [[ $(uname -s)-$(uname -m) == Linux-aarch64 ]]; then
    go run ./internal/cmd/build_guest
  else
    CGO_ENABLED=0 GOOS=linux GOARCH=arm64 go build -o build/build_guest ./internal/cmd/build_guest
    docker run --rm --platform linux/arm64 -w /src \
      -v "$PWD/Guest:/src/Guest" -v "$PWD/build:/src/build" \
      -v swipterm-guest:/root/.cache/swipterm-guest ubuntu:24.04 bash -ec '
        apt-get update -qq
        apt-get install -y --no-install-recommends ca-certificates gcc libc6-dev clang make xz-utils
        ./build/build_guest
      '
  fi
  mkdir "$work/guest"
  cp build/initramfs.cpio.gz "$work/guest"
  mv "$work/guest" "$stage/$GUEST_TAG"
fi

if [[ $1 == release_guest ]]; then
  "$tool" upload "$GUEST_TAG"
  exit 0
fi

if [[ $BINARY_EXISTS == false && ! -d $stage/$BINARY_TAG ]]; then
  if [[ $GUEST_EXISTS == true ]]; then
    rm -f build/initramfs.cpio.gz
  else
    cp "$stage/$GUEST_TAG/initramfs.cpio.gz" build/
  fi
  go run ./internal/cmd/build_libswipterm -archive
  mkdir "$work/binary"
  cp "$bindings" build/CLibSwipterm.xcframework.zip build/LibSwiptermKernel.xcframework.zip \
    build/LibSwiptermDarwin.xcframework.zip build/LibSwiptermDarwinWorker.xcframework.zip "$work/binary"
  mv "$work/binary" "$stage/$BINARY_TAG"
fi

echo "$commit $VERSION $GUEST_TAG $BINARY_TAG" > "$work/plan"
rm -f "$stage/published"
mv "$work/plan" "$plan"
echo "Prepared SwiptermKit $VERSION ($BINARY_TAG)"
