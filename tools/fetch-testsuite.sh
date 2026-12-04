#!/bin/sh
# Download pinned WABT and the WebAssembly 1.0 spec tests, then convert every
# core .wast file to JSON + .wasm.
# usage: tools/fetch-testsuite.sh CACHE_DIR     (macOS arm64 only for now)
set -eu

[ $# -eq 1 ] || { echo "usage: $0 CACHE_DIR" >&2; exit 2; }
mkdir -p "$1"
cache=$(cd "$1" && pwd)

wabt_ver=1.0.42
wabt_sha=3f654779b436c628db3ca4323c51538815f5fbc887a6d5f3bb1c18d36281e240
spec_rev=f750d21dcc4903280b4db80ca81795968c5557f4   # branch w3c-1.0

wabt_tar=wabt-$wabt_ver-macos-arm64.tar.gz
wabt_dir=$cache/wabt-$wabt_ver
spec_dir=$cache/spec-w3c-1.0
out=$cache/testsuite-json
mkdir -p "$cache/dl"

if [ ! -f "$cache/dl/$wabt_tar" ]; then
    curl -sSfL -o "$cache/dl/$wabt_tar" \
        "https://github.com/WebAssembly/wabt/releases/download/$wabt_ver/$wabt_tar"
fi
echo "$wabt_sha  $cache/dl/$wabt_tar" | shasum -a 256 -c - >/dev/null

if [ ! -f "$cache/dl/spec-$spec_rev.tar.gz" ]; then
    curl -sSfL -o "$cache/dl/spec-$spec_rev.tar.gz" \
        "https://github.com/WebAssembly/spec/archive/$spec_rev.tar.gz"
fi

mkdir -p "$wabt_dir" "$spec_dir" "$out"
tar -xzf "$cache/dl/$wabt_tar" -C "$wabt_dir"
tar -xzf "$cache/dl/spec-$spec_rev.tar.gz" -C "$spec_dir"

wast2json=$wabt_dir/wabt-$wabt_ver/bin/wast2json
# Turn off post-1.0 features that WABT enables by default. Import/export of
# mutable globals stays on: the w3c-1.0 tests use it.
flags="--disable-saturating-float-to-int
 --disable-sign-extension --disable-simd --disable-multi-value
 --disable-bulk-memory --disable-reference-types --disable-exceptions
 --disable-tail-call --disable-memory64 --disable-multi-memory
 --disable-extended-const"

count=0
for f in "$spec_dir/spec-$spec_rev"/test/core/*.wast; do
    name=$(basename "$f" .wast)
    # shellcheck disable=SC2086
    "$wast2json" $flags "$f" -o "$out/$name.json"
    count=$((count + 1))
done
echo "converted $count .wast files into $out"
