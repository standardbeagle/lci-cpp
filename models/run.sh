#!/usr/bin/env bash
# The models tier: check every lifecycle model, model-check it and the hand-written TLA+ with
# TLC, then drive a built lci through every generated scenario.
#
#   models/run.sh [--lci PATH] [--lci-next PATH] [--out DIR] [--only STAGE]...
#
#   --lci PATH       the build under test (default: build/release/src/lci)
#   --lci-next PATH  a build with a different version, for the upgrade transitions; without
#                    it those steps are reported not checked
#   --out DIR        where results go (default: build/models)
#   --only STAGE     run only these stages: check, tlc, tla, run, repro (repeatable)
#
# Needs: statewalk (1.9+) on PATH, docker for TLC, python3 for the driver. Run it under
# `tman run --` so TLC's containers belong to the run. Exit 0 when every result matches
# models/expected.tsv, 1 otherwise; a finding listed there (an open issue) is expected until
# its fix lands and the line is removed.
set -uo pipefail

here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/.." && pwd)
lci="$repo/build/release/src/lci"
lci_next=""
out="$repo/build/models"
stages=()
while [[ $# -gt 0 ]]; do
    case "$1" in
        --lci) lci=$2; shift 2 ;;
        --lci-next) lci_next=$2; shift 2 ;;
        --out) out=$2; shift 2 ;;
        --only) stages+=("$2"); shift 2 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
done
want() { [[ ${#stages[@]} -eq 0 ]] || [[ " ${stages[*]} " == *" $1 "* ]]; }

mkdir -p "$out"
summary="$out/summary.tsv"
: >"$summary"
unexpected=0

# expected.tsv: <stage>\t<subject>\t<result>\t<note>. Anything not listed must pass.
expected_result() {
    awk -F'\t' -v s="$1" -v n="$2" '$1==s && $2==n {print $3; exit}' "$here/expected.tsv"
}
record() {  # stage subject result detail
    local exp
    exp=$(expected_result "$1" "$2")
    [[ -z "$exp" ]] && exp=pass
    local verdict=ok
    if [[ "$3" != "$exp" ]]; then verdict=UNEXPECTED; unexpected=1; fi
    printf '%s\t%s\t%s\texpected %s\t%s\t%s\n' "$1" "$2" "$3" "$exp" "$verdict" "$4" | tee -a "$summary"
}

models=("$here"/statewalk/*.kdl)

if want check; then
    for m in "${models[@]}"; do
        n=$(basename "$m" .kdl)
        statewalk check "$m" --out "$out/check/$n" --json >"$out/check-$n.json" 2>"$out/check-$n.log"
        rc=$?
        record check "$n" "$([[ $rc -eq 0 ]] && echo pass || echo "exit$rc")" \
            "$(python3 "$here/summarize.py" check "$out/check-$n.json")"
    done
fi

if want tlc; then
    for m in "${models[@]}"; do
        n=$(basename "$m" .kdl)
        statewalk tlc "$m" --out "$out/tlc/$n" --json >"$out/tlc-$n.json" 2>"$out/tlc-$n.log"
        rc=$?
        record tlc "$n" "$([[ $rc -eq 0 ]] && echo pass || echo "exit$rc")" \
            "$(python3 "$here/summarize.py" tlc "$out/tlc-$n.json")"
    done
fi

if want tla; then
    for cfg in "$here"/tla/*.cfg; do
        n=$(basename "$cfg" .cfg)
        "$here/tla/tlc.sh" "$cfg" "$out/tla" >/dev/null 2>&1
        rc=$?
        f="$out/tla/$n.out"
        inv=$(grep -oE 'Invariant [A-Za-z]+ is violated' "$f" | head -1 | awk '{print $2}')
        states=$(grep -oE '[0-9,]+ distinct states found' "$f" | tail -1)
        case $rc in
            0) res=pass ;;
            12) res="violated:$inv" ;;
            *) res="exit$rc" ;;
        esac
        record tla "$n" "$res" "$states"
    done
fi

if want run; then
    export LCI_BIN="$lci"
    export LCI_MODELS_ARTIFACTS="$out/artifacts"
    [[ -n "$lci_next" ]] && export LCI_BIN_NEXT="$lci_next"
    for m in "${models[@]}"; do
        n=$(basename "$m" .kdl)
        statewalk gen "$m" --out "$out/gen/$n" >/dev/null
        feats=("$out/gen/$n/transitions.feature" "$out/gen/$n/pairs.feature")
        refusals=()
        # Refusal probes only where the model's actions are lci's own commands.
        if [[ "$n" == "server-lifecycle" ]]; then
            feats+=("$out/gen/$n/refusals.feature"); refusals=(--refusals)
        fi
        statewalk run "$m" "${feats[@]}" --driver "python3 $here/driver/lci_driver.py" \
            "${refusals[@]}" --deadline 180 --junit "$out/run-$n.junit.xml" \
            --json >"$out/run-$n.json" 2>"$out/run-$n.log"
        rc=$?
        # One record per distinct failure (kind action@from), so a known defect listed in
        # expected.tsv cannot hide a new one behind the model's overall exit code.
        fails=$(python3 "$here/summarize.py" failures "$out/run-$n.json")
        while IFS=$'\t' read -r sig detail; do
            [[ -n "$sig" ]] && record failure "$n: $sig" present "$detail"
        done <<<"$fails"
        rc_res=pass
        [[ $rc -ne 0 && $rc -ne 1 ]] && rc_res="exit$rc"
        [[ $rc -eq 1 && -z "$fails" ]] && rc_res="exit1"
        record run "$n" "$rc_res" "$(python3 "$here/summarize.py" run "$out/run-$n.json")"
    done
fi

if want repro; then
    export LCI_BIN="$lci"
    for r in "$here"/repro/*.py; do
        n=$(basename "$r" .py)
        [[ "$n" == repro_common ]] && continue
        python3 "$r" >"$out/repro-$n.log" 2>&1
        rc=$?
        # A repro that no longer reproduces passes: its finding is fixed.
        case $rc in 0) res=pass ;; 1) res=reproduced ;; *) res="exit$rc" ;; esac
        record repro "$n" "$res" "$(tail -1 "$out/repro-$n.log")"
    done
fi

echo "summary: $summary"
exit $unexpected
