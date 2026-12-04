#!/bin/sh
# Download a pinned wasi-sdk, the clang used by tools/c-differential.py.
# usage: tools/fetch-wasi-sdk.sh CACHE_DIR      (macOS arm64, Linux x64 and arm64)
set -eu

[ $# -eq 1 ] || { echo "usage: $0 CACHE_DIR" >&2; exit 2; }
mkdir -p "$1/dl"
cache=$(cd "$1" && pwd)

case "$(uname -s)-$(uname -m)" in
    Darwin-arm64)
        platform=arm64-macos
        sha=9c59398106b417f8f14913380fdf0097a8cc0ff4af9eb3ce0065a859e88d49e9 ;;
    Linux-x86_64)
        platform=x86_64-linux
        sha=b761e3a0721dbae9c09a0059e5fdb2bf917d1b4a8a7b430fb3b5aafb0984b2c4 ;;
    Linux-aarch64)
        platform=arm64-linux
        sha=f7e243dff54d60bcc576e94d6166b69f410f2500ae4a9ceef34315be10e77971 ;;
    *) echo "no pinned wasi-sdk for this platform" >&2; exit 1 ;;
esac

tar=wasi-sdk-34.0-$platform.tar.gz
if [ ! -f "$cache/dl/$tar" ]; then
    curl -sSfL -o "$cache/dl/$tar" \
        "https://github.com/WebAssembly/wasi-sdk/releases/download/wasi-sdk-34/$tar"
fi
echo "$sha  $cache/dl/$tar" | shasum -a 256 -c - >/dev/null
if [ ! -x "$cache/wasi-sdk-34/bin/clang" ]; then
    mkdir -p "$cache/wasi-sdk-34"
    tar -xzf "$cache/dl/$tar" -C "$cache/wasi-sdk-34" --strip-components 1
fi
echo "wasi-sdk in $cache/wasi-sdk-34"
