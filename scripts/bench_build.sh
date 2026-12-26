#!/usr/bin/env bash
# Builds lci_benchmarks of a commit in a clone of its own, so the checkout stays as it is.
#   scripts/bench_build.sh <clone> <commit> <program> [cmake arguments...]
# <clone> is made if it isn't there. Building a second commit in the same clone only builds what changed.
set -euo pipefail
clone=$1 commit=$2 program=$3
shift 3
repo=$(cd "$(dirname "$0")/.." && pwd)
git -C "$repo" cat-file -e "$commit^{commit}" || {
  echo "bench_build: $commit is not in this checkout; does it have the whole history?" >&2
  exit 2
}
[ -d "$clone/.git" ] || git clone -q --shared --no-checkout "$repo" "$clone"
git -C "$clone" checkout -q --force --detach "$commit"
# --fresh: settings of the commit built here before must not stay in the cache.
(cd "$clone" && cmake --preset release --fresh "$@")
# The number is needed: a bare --parallel ignores CMAKE_BUILD_PARALLEL_LEVEL, and make then starts
# a compiler for every file at once.
cmake --build "$clone/build/release" --target lci_benchmarks --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"
mkdir -p "$(dirname "$program")"
cp "$clone/build/release/tests/lci_benchmarks" "$program"
echo "bench_build: $program is $(git -C "$clone" log -1 --format='%h %s')"
