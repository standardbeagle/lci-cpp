#!/usr/bin/env bash
# run.sh <lci binary> <work dir>: compares the answers of lci with those of language servers.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); lci=$(realpath "$1"); mkdir -p "$2"; work=$(cd "$2" && pwd)
[ -d "$work/repos/cpp/build" ] || "$here/setup.sh" "$work"
[ -d "$work/truth" ] || "$here/truth.sh" "$work" "$work/truth"
[ -d "$work/truth-wide" ] || FILES=100000 SYMBOLS=0 "$here/truth.sh" "$work" "$work/truth-wide"
python3 "$here/compare.py" "$lci" "$work/truth" "$work/repos" "$work/out"
python3 "$here/outlines.py" "$lci" "$work/truth-wide" "$work/repos"
echo "every difference: $work/out/<language>.txt"
