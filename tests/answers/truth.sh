#!/usr/bin/env bash
# truth.sh <work dir> <out dir> [language...]: stores the answers of the language servers.
# FILES and SYMBOLS set the size of the sample, see oracle.py.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd); work=$(cd "$1" && pwd); mkdir -p "$2"; out=$(cd "$2" && pwd); shift 2
tools=$work/tools; node=$tools/node_modules/.bin; cd "$work"
ask() {
  local lang=$1; shift
  LSP_LOG=$out/$lang.log timeout 900 python3 "$here/oracle.py" "$lang" "repos/$lang" "$out/$lang.json" -- "$@" ||
    { echo "$lang failed, see $out/$lang.log"; return 1; }
}
status=0
[ $# -gt 0 ] || set -- cpp go py ts svelte cs
for lang in "$@"; do
  case $lang in
    cpp) ask cpp "$tools/venv/bin/clangd" --background-index "--compile-commands-dir=$work/repos/cpp/build" ;;
    go) ask go "$tools/bin/gopls" ;;
    py) ask py "$node/pyright-langserver" --stdio ;;
    ts) ask ts "$node/typescript-language-server" --stdio ;;
    svelte) ask svelte "$node/svelteserver" --stdio ;;
    cs) ask cs "$tools/bin/csharp-ls" server --stdio ;;
    *) echo "unknown language $lang"; false ;;
  esac || status=1
done
exit $status
