#!/usr/bin/env bash
# setup.sh <work dir>: fetches the six repositories at fixed commits and the language servers.
# Needs git, node, python3, go, dotnet and cmake. It runs the build tools of those repositories.
set -euo pipefail
work=$1; mkdir -p "$work/repos" "$work/tools"; cd "$work"
get() {
  [ -d "repos/$1" ] && return
  git init -q "repos/$1"
  git -C "repos/$1" fetch -q --depth 50 "https://github.com/$2" "$3"
  git -C "repos/$1" checkout -q --detach FETCH_HEAD
}
get cs serilog/serilog f951c20cbccf2154eb09920437bd95e8b37f75c0
get ts sindresorhus/ky 1feef4d0774c3704a5bf1e36f3c9f4e10367b72a
get svelte huntabyte/bits-ui f49051a6262b7a7f5a4a735b9194ad7ffc35a0b5
get go pocketbase/pocketbase 7f2773ec234b62d0b80ca47c508397cb3d0da3ea
get py pallets/flask 49943b5a94413a530761350f04e896f76e8d620e
get cpp ninja-build/ninja c81aa3f9d4656974ddff6fa108705dc266b7cebf
cd tools
[ -f package.json ] || npm init -y >/dev/null
npm install --silent --no-fund --no-audit \
  typescript@5.9.3 typescript-language-server@6.1.0 svelte-language-server@0.19.3 pyright@1.1.414
[ -d venv ] || python3 -m venv venv
venv/bin/pip -q install clangd==22.1.1
GOBIN=$PWD/bin go install golang.org/x/tools/gopls@v0.25.0
[ -x bin/csharp-ls ] || dotnet tool install --tool-path "$PWD/bin" csharp-ls --version 0.30.0
cd ../repos
cmake -S cpp -B cpp/build -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DBUILD_TESTING=ON >/dev/null
(cd go && go mod download)
(cd cs && dotnet restore >/dev/null)
(cd ts && npm install --silent --no-fund --no-audit)
