#!/usr/bin/env bash
# Writes zcashd-compat's NU8 differential dump and Zakura's, and compares them (SPEC.md).
#
# Usage: qa/zcash/nu8-diff/run.sh [--window] [--fail-on-diff]   (from the repository root, after a build)
#
# Zakura's dump comes from `nu8x_dump` in valargroup/pq-fuzz at PQ_FUZZ_REV, which links stock
# Zakura at ZAKURA_REV. The script builds it unless NU8X_DUMP names a built binary.
# NU8_DIFF_WORK sets the work directory (default: a new temporary directory).
# --window compares A +- 10 and the structural rows, for CI. Without it the scan is the full
# one, which belongs on the campaign node.
set -euo pipefail

# PQ_FUZZ_REV must stay reachable on pq-fuzz: once the pq-fuzz PR that adds nu8x_dump merges,
# repin it to the commit on pq-fuzz `main`.

PQ_FUZZ_REV=72675cafac649b14b9448a1114f42a9b9d7e55f2
ZAKURA_REV=b613f680f920c3d5eea331705962a2d79ad4859a

HERE="$(cd "$(dirname "$0")" && pwd)"
WINDOW=0
COMPARE_ARGS=()
DUMP_ARGS=()
for arg in "$@"; do
    case "$arg" in
        --window) WINDOW=1; DUMP_ARGS+=(--window) ;;
        --fail-on-diff) COMPARE_ARGS+=(--fail-on-diff) ;;
        *) echo "usage: $0 [--window] [--fail-on-diff]" >&2; exit 2 ;;
    esac
done
WORK="${NU8_DIFF_WORK:-$(mktemp -d)}"
mkdir -p "$WORK"

if [ -z "${NU8X_DUMP:-}" ]; then
    SRC="$WORK/pq-fuzz"
    if [ ! -d "$SRC/.git" ]; then
        git init -q "$SRC"
        git -C "$SRC" remote add origin https://github.com/valargroup/pq-fuzz.git
    fi
    git -C "$SRC" fetch -q --depth 1 origin "$PQ_FUZZ_REV"
    git -C "$SRC" checkout -q --detach FETCH_HEAD
    if ! grep -q "rev = \"$ZAKURA_REV\"" "$SRC/tools/nu8x-dump/Cargo.toml"; then
        echo "pq-fuzz $PQ_FUZZ_REV does not pin Zakura $ZAKURA_REV; update ZAKURA_REV" >&2
        exit 1
    fi
    "${CARGO:-cargo}" build --release --locked \
        --manifest-path "$SRC/tools/nu8x-dump/Cargo.toml" --target-dir "$WORK/target"
    NU8X_DUMP="$WORK/target/release/nu8x_dump"
fi

NU8_DIFF_OUT="$WORK/zcashd.jsonl" NU8_DIFF_WINDOW="$WINDOW" \
    ./src/zcash-gtest --gtest_also_run_disabled_tests --gtest_filter=NU8Diff.DISABLED_Dump
"$NU8X_DUMP" "${DUMP_ARGS[@]}" "$WORK/zakura.jsonl"
python3 "$HERE/../nu7-diff/compare.py" "${COMPARE_ARGS[@]}" "$WORK/zcashd.jsonl" "$WORK/zakura.jsonl"
