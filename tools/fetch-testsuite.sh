#!/bin/sh
# Download pinned WABT and the WebAssembly 1.0 spec tests, then convert every
# core .wast file to JSON + .wasm. Also converts, into testsuite2-json, the 2.0
# test files that cover the later additions Pebble has.
# usage: tools/fetch-testsuite.sh CACHE_DIR     (macOS arm64, Linux x64 and arm64)
set -eu

[ $# -eq 1 ] || { echo "usage: $0 CACHE_DIR" >&2; exit 2; }
mkdir -p "$1"
cache=$(cd "$1" && pwd)

wabt_ver=1.0.42
spec_rev=f750d21dcc4903280b4db80ca81795968c5557f4   # branch w3c-1.0
spec2_rev=fffc6e12fa454e475455a7b58d3b5dc343980c10  # branch wg-2.0
spec2_tests="i32 i64 conversions memory_copy memory_fill"

case "$(uname -s)-$(uname -m)" in
    Darwin-arm64)
        platform=macos-arm64
        wabt_sha=3f654779b436c628db3ca4323c51538815f5fbc887a6d5f3bb1c18d36281e240 ;;
    Linux-x86_64)
        platform=linux-x64
        wabt_sha=84895407a6bbb80e918f33b16b2fb2206021c150b6bc9ff6f761263a745ab131 ;;
    Linux-aarch64)
        platform=linux-arm64
        wabt_sha=a7632c1cc66f70886441842ecf5a2ffa91a98c79e026059458451234ad013ea8 ;;
    *) echo "no pinned WABT build for this platform" >&2; exit 1 ;;
esac

wabt_tar=wabt-$wabt_ver-$platform.tar.gz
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

if [ ! -f "$cache/dl/spec-$spec2_rev.tar.gz" ]; then
    curl -sSfL -o "$cache/dl/spec-$spec2_rev.tar.gz" \
        "https://github.com/WebAssembly/spec/archive/$spec2_rev.tar.gz"
fi
spec2_dir=$cache/spec-wg-2.0
out2=$cache/testsuite2-json
mkdir -p "$spec2_dir" "$out2"
tar -xzf "$cache/dl/spec-$spec2_rev.tar.gz" -C "$spec2_dir"
for name in $spec2_tests; do
    "$wast2json" "$spec2_dir/spec-$spec2_rev/test/core/$name.wast" -o "$out2/$name.json"
done
echo "converted 2.0 tests ($spec2_tests) into $out2"
