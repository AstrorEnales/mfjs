#!/bin/bash
# Build SpiderMonkey for this platform: the Firefox commit in `version` with the changes in
# `patches`, installed to install/. Needs the tools of tools/toolchain.sh and Python 3.10 or
# later; on Windows it runs in the shell of MozillaBuild. Installs Rust if it is missing.
#
#   WORK    where to download and build, build/ by default (7 GB)
#   PREFIX  where to install, install/ by default
#   JOBS    parallel jobs, all cores by default
#
# Derived from setup.sh of PythonMonkey (https://github.com/Distributive-Network/PythonMonkey),
# Copyright (c) 2023-2024 Distributive Corp., MIT license.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
work=${WORK:-$here/build}
prefix=${PREFIX:-$here/install}
jobs=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || getconf NPROCESSORS_ONLN 2>/dev/null || echo "${NUMBER_OF_PROCESSORS:-2}")}
commit=$(tr -d '\r\n' < "$here/version")

case "$OSTYPE" in
  linux*) platform=linux ;;
  darwin*) platform=macos ;;
  msys* | cygwin*) platform=windows ;;
  *) echo "Unsupported system: $OSTYPE"; exit 1 ;;
esac

# download <url> <file>. Tries again on any error, for about eight minutes: GitHub packs the archive
# on demand and answers 429 when it is asked too often meanwhile, as by all jobs of a workflow.
# (The curl of Ubuntu 20.04 lacks --retry-all-errors.)
download() {
  local wait
  for wait in 30 60 120 240 0; do
    if curl --proto '=https' --tlsv1.2 -fsSL -o "$2.part" "$1"; then
      mv "$2.part" "$2"
      return
    fi
    if [ "$wait" != 0 ]; then
      echo "Trying again in $wait seconds: $1"
      sleep "$wait"
    fi
  done
  return 1
}

mkdir -p "$work" "$prefix"

# SpiderMonkey's configure asks for rustc 1.90 or later and finds it in ~/.cargo/bin
if ! { command -v rustup > /dev/null && rustup default 2> /dev/null | grep -q '^1\.90'; }; then
  host=()
  if [ "$platform" = windows ]; then
    host=(--default-host "$(clang --print-target-triple)")
  fi
  download https://raw.githubusercontent.com/rust-lang/rustup/refs/tags/1.28.2/rustup-init.sh "$work/rustup-init.sh"
  sh "$work/rustup-init.sh" -y ${host[@]+"${host[@]}"} --default-toolchain 1.90.0
fi
command -v cbindgen > /dev/null || "$HOME/.cargo/bin/cargo" install cbindgen

source=$work/firefox
stamp=$(cat "$here/version" "$here"/patches/*.patch | cksum)
if [ "$(cat "$source/.mfjs" 2> /dev/null)" != "$stamp" ]; then
  archive=$work/firefox-$commit.zip
  if [ ! -f "$archive" ]; then
    download "https://github.com/mozilla-firefox/firefox/archive/$commit.zip" "$archive"
  fi
  rm -rf "$source" "$work/firefox-$commit"
  # Without large folders of tests: the build does not need them, and on Windows unzip fails if a
  # path gets longer than 260 characters, as many of theirs do. It does need the tests' tools.
  top=firefox-$commit
  unzip -q "$archive" -d "$work" -x "$top/js/src/tests/test262/*" "$top/mobile/android/android-components/*" \
    "$top/testing/web-platform/meta/*" "$top/testing/web-platform/tests/*" "$top/tools/lint/test/*"
  unzip -q "$archive" "$top/testing/web-platform/tests/tools/*" -d "$work"
  mv "$work/$top" "$source"
  for patch in "$here"/patches/*.patch; do
    echo "Applying $(basename "$patch")"
    patch -d "$source" -p1 --forward < "$patch"
  done
  echo "$stamp" > "$source/.mfjs"
fi

options=(
  "--target=$(clang --print-target-triple)"
  "--prefix=$prefix"
  --with-intl-api
  --disable-debug-symbols
  --disable-jemalloc
  --disable-tests
  --disable-bootstrap
  --enable-optimize
)
if [ "$platform" != windows ]; then
  options+=(--without-system-zlib)
fi
if [ "$platform" = macos ]; then
  options+=(--enable-linker=ld64)
fi
mkdir -p "$source/js/src/_build"
cd "$source/js/src/_build"
../configure "${options[@]}"
make "-j$jobs"
make install

rm -f "$prefix"/lib/*.ajs # the static library, as large as the shared one
mkdir -p "$prefix/share"
cp "$source/toolkit/content/license.html" "$prefix/share/spidermonkey-license.html"
if [ "$platform" = macos ]; then
  # Let programs find the library through their rpath, not at the path of this build
  library=$(echo "$prefix"/lib/libmozjs-*.dylib)
  install_name_tool -id "@rpath/$(basename "$library")" "$library"
fi
echo "Installed to $prefix"
