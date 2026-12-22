#!/bin/bash
# Build SpiderMonkey for this platform: the Firefox commit in `version` with the changes in
# `patches`, installed to install/. Needs the tools of tools/toolchain.sh and Python 3.10 or
# later. Brings its own Rust, in the work folder; on Windows, it needs an installed one and
# runs in the shell of MozillaBuild.
#
#   WORK          where to download and build, build/ by default (7 GB)
#   PREFIX        where to install, install/ by default
#   JOBS          parallel jobs, all cores by default
#   GITHUB_TOKEN  used to download from GitHub, which limits anonymous downloads; optional
#
# Derived from setup.sh of PythonMonkey (https://github.com/Distributive-Network/PythonMonkey),
# Copyright (c) 2023-2024 Distributive Corp., MIT license.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
work=${WORK:-$here/build}
prefix=${PREFIX:-$here/install}
jobs=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || getconf NPROCESSORS_ONLN 2>/dev/null || echo "${NUMBER_OF_PROCESSORS:-2}")}
commit=$(tr -d '\r\n' < "$here/version")
token=${GITHUB_TOKEN:-}
unset GITHUB_TOKEN # nothing else run here needs it

case "$OSTYPE" in
  linux*) platform=linux ;;
  darwin*) platform=macos ;;
  msys* | cygwin*) platform=windows ;;
  *) echo "Unsupported system: $OSTYPE"; exit 1 ;;
esac

# Run a command that downloads, again after a pause if it fails.
retry() {
  local wait
  for wait in 30 60 120 240 0; do
    if "$@"; then
      return
    fi
    if [ "$wait" != 0 ]; then
      echo "Trying again in $wait seconds: $1 $2 ..."
      sleep "$wait"
    fi
  done
  return 1
}

mkdir -p "$work" "$prefix"

# SpiderMonkey's configure asks for rustc 1.90 and cbindgen 0.29.4 or later, and looks for them in
# $CARGO_HOME/bin first. The defaults of a Rust that is installed are never changed
unset RUSTUP_TOOLCHAIN
if [ "$platform" = windows ]; then
  # CARGO_HOME and RUSTUP_HOME do not reach the installer from the shell of MozillaBuild, so this
  # adds the version to the Rust that is installed, and selects it for this build
  export PATH="$PATH:$HOME/.cargo/bin"
  if ! command -v rustup > /dev/null; then
    echo "Install Rust first, from https://rustup.rs"
    exit 1
  fi
  rust=1.90.0-$(clang --print-target-triple) # not the one for MinGW
  retry rustup toolchain install "$rust" --profile minimal --no-self-update
  export RUSTUP_TOOLCHAIN=$rust
  command -v cbindgen > /dev/null || retry cargo install cbindgen
else
  # Its own Rust, whatever else there is: configure does not work with that of Homebrew
  export CARGO_HOME=$work/cargo RUSTUP_HOME=$work/rustup
  if ! "$CARGO_HOME/bin/rustc" --version 2> /dev/null | grep -q '^rustc 1\.90\.'; then
    retry curl --proto '=https' --tlsv1.2 -fsSL -o "$work/rustup-init.sh" \
      https://raw.githubusercontent.com/rust-lang/rustup/refs/tags/1.28.2/rustup-init.sh
    retry sh "$work/rustup-init.sh" -y --no-modify-path --profile minimal --default-toolchain 1.90.0
  fi
  if [ ! -x "$CARGO_HOME/bin/cbindgen" ]; then
    retry "$CARGO_HOME/bin/cargo" install cbindgen
  fi
fi

source=$work/firefox
stamp=$(cat "$here/version" "$here"/patches/*.patch | cksum)
if [ "$(cat "$source/.mfjs" 2> /dev/null)" != "$stamp" ]; then
  # With git and not as an archive, which GitHub packs on demand and often refuses to (error 429)
  rm -rf "$source"
  git init -q "$source"
  git -C "$source" remote add origin https://github.com/mozilla-firefox/firefox
  # As it is in the repository, also where git is set up to convert line endings
  git -C "$source" config core.autocrlf false
  git -C "$source" config core.eol lf
  git -C "$source" config core.longpaths true
  # Leave out large folders of tests with long paths. The build uses the tools among them
  git -C "$source" config core.sparseCheckout true
  git -C "$source" config core.sparseCheckoutCone false
  mkdir -p "$source/.git/info"
  cat > "$source/.git/info/sparse-checkout" << 'END'
/*
!/js/src/tests/test262/
!/mobile/android/android-components/
!/testing/web-platform/meta/
!/testing/web-platform/tests/*
/testing/web-platform/tests/tools/
!/tools/lint/test/
END
  login=()
  if [ -n "$token" ]; then
    login=(-c "http.https://github.com/.extraheader=AUTHORIZATION: basic $(printf 'x-access-token:%s' "$token" | base64 | tr -d '\n')")
  fi
  retry git -C "$source" ${login[@]+"${login[@]}"} fetch -q --no-tags --depth 1 origin "$commit"
  git -C "$source" -c advice.detachedHead=false checkout -q FETCH_HEAD
  rm -rf "$source/.git"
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
