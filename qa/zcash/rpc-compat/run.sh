#!/usr/bin/env bash
# Record the RPC responses of a release binary and a candidate binary on the same
# Regtest script, then compare them. See README.md.
set -euo pipefail

usage() {
  echo "usage: $0 --baseline ZCASHD --zcashd ZCASHD --zakurad ZAKURAD --workdir DIR" \
       "[--nu8-height H [--pqnet-smoke PQNET_SMOKE]]" >&2
  exit 2
}

baseline= zcashd= zakurad= workdir= candidate_args=()
while [ $# -gt 0 ]; do
  case "$1" in
    --baseline) baseline="$2"; shift 2 ;;
    --zcashd) zcashd="$2"; shift 2 ;;
    --zakurad) zakurad="$2"; shift 2 ;;
    --workdir) workdir="$2"; shift 2 ;;
    --nu8-height|--pqnet-smoke) candidate_args+=("$1" "$2"); shift 2 ;;
    *) usage ;;
  esac
done
[ -n "$baseline" ] && [ -n "$zcashd" ] && [ -n "$zakurad" ] && [ -n "$workdir" ] || usage

here="$(cd "$(dirname "$0")" && pwd)"
python="${PYTHON:-python3}"
mkdir "$workdir"
workdir="$(cd "$workdir" && pwd)"

# The two runs use separate datadirs and ports, so they run at once.
"$python" "$here/driver.py" --zcashd "$baseline" --zakurad "$zakurad" \
  --out "$workdir/baseline.json" --workdir "$workdir/baseline" > "$workdir/baseline.log" 2>&1 &
base_pid=$!
"$python" "$here/driver.py" --zcashd "$zcashd" --zakurad "$zakurad" "${candidate_args[@]}" \
  --out "$workdir/candidate.json" --workdir "$workdir/candidate" > "$workdir/candidate.log" 2>&1 &
candidate_pid=$!
status=0
wait "$base_pid" || { echo "Baseline run failed:"; tail -n 30 "$workdir/baseline.log"; status=1; }
wait "$candidate_pid" || { echo "Candidate run failed:"; tail -n 30 "$workdir/candidate.log"; status=1; }
[ "$status" -eq 0 ] || exit "$status"

"$python" "$here/compare.py" "$workdir/baseline.json" "$workdir/candidate.json" | tee "$workdir/report.txt"
