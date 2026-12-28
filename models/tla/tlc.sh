#!/usr/bin/env bash
# Model-check one configuration with TLC, in a container. The configuration is checked against
# MC.tla, or against the module its `\* module: <name>` line names.
#
#   models/tla/tlc.sh <config.cfg> [out-dir]
#
# TLC runs in eclipse-temurin:21-jre with --rm and --network none, labelled with the
# tman run it belongs to (TMAN_RUN_ID), the same way `statewalk tlc` runs it. Run the
# script under `tman run --` so a run that dies cannot leave its container behind.
# TLC_HEAP bounds the JVM heap (default 2g). tla2tools.jar is shared with statewalk's
# cache (~/.cache/statewalk); it is fetched once if absent.
#
# Prints TLC's output and leaves it in <out-dir>/<config>.out. Exit status is TLC's:
# 0 no error, 12 an invariant violated (TLC's code for a safety violation), other
# non-zero values for a TLC or docker failure.
set -euo pipefail

cfg=${1:?usage: tlc.sh <config.cfg> [out-dir]}
here=$(cd "$(dirname "$0")" && pwd)
out=${2:-"$here/out"}
name=$(basename "$cfg" .cfg)
module=$(sed -n 's/^\\\* module: //p' "$here/$name.cfg")
module=${module:-MC}

TLA_VERSION=1.8.0
IMAGE=${TLC_IMAGE:-eclipse-temurin:21-jre}
cache=${STATEWALK_CACHE:-"$HOME/.cache/statewalk"}
jar="$cache/tla2tools-$TLA_VERSION.jar"
if [[ ! -f "$jar" ]]; then
    mkdir -p "$cache"
    curl -fsSL -o "$jar.part" \
        "https://github.com/tlaplus/tlaplus/releases/download/v$TLA_VERSION/tla2tools.jar"
    mv "$jar.part" "$jar"
fi

# TLC writes its states directory next to the spec, so it works on a copy.
work="$out/$name"
rm -rf "$work"
mkdir -p "$work"
cp "$here"/*.tla "$work/"
cp "$here/$name.cfg" "$work/"

set +e
# As the calling user, so what TLC leaves in <out-dir> (its states directory survives a
# violation) stays removable without root.
docker run --rm --network none --label "tman.run=${TMAN_RUN_ID:-}" \
    --user "$(id -u):$(id -g)" -e HOME=/tmp \
    -v "$work:/spec" -v "$jar:/opt/tla2tools.jar:ro" -w /spec \
    "$IMAGE" java -XX:+UseParallelGC -Xmx"${TLC_HEAP:-2g}" -cp /opt/tla2tools.jar tlc2.TLC \
    -workers auto -cleanup -config "$name.cfg" "$module.tla" >"$out/$name.out" 2>&1
status=$?
set -e
rm -rf "$work/states"
cat "$out/$name.out"
exit $status
