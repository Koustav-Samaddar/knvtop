#!/bin/bash
# Multi-node aggregation smoke test (Linux, no SSH required).
#
# Validates two things end-to-end:
#   1. `knvtop --agent` emits well-formed NDJSON snapshots with the schema the
#      consumer expects (verified by a Python parser).
#   2. `knvtop --remote LABEL` (with KNVTOP_REMOTE_CMD bypassing SSH) successfully
#      enumerates a remote device and runs without crashing.
#
# Usage:  tests/agent_smoke.sh [path-to-knvtop-binary]
#
# Exits 0 on success, non-zero on any failure.

set -eo pipefail

KNVTOP="${1:-${KNVTOP_BIN:-build/src/nvtop}}"
# Resolve to absolute path so we can pass it via KNVTOP_REMOTE_CMD without
# being subject to the test's working directory.
if [[ -x "$KNVTOP" ]]; then
  KNVTOP=$(realpath "$KNVTOP")
else
  echo "FAIL: knvtop binary not found or not executable: $KNVTOP" >&2
  exit 2
fi

WORKDIR=$(mktemp -d)
trap 'rm -rf "$WORKDIR"' EXIT

echo "==> 1. Agent emits valid NDJSON"
# Use `sleep 5 | ...` to keep stdin open so the agent doesn't EOF-exit immediately.
( timeout 1s sh -c "sleep 5 | $KNVTOP --agent --label utest -d 1" 2>/dev/null \
    || true ) > "$WORKDIR/snaps.ndjson"

LINE_COUNT=$(grep -c '^{' "$WORKDIR/snaps.ndjson" || true)
if [[ "$LINE_COUNT" -lt 2 ]]; then
  echo "FAIL: expected at least 2 NDJSON lines, got $LINE_COUNT" >&2
  exit 1
fi
echo "    emitted $LINE_COUNT snapshot(s)"

python3 - "$WORKDIR/snaps.ndjson" <<'PYEOF'
import json, sys
path = sys.argv[1]
lines = [l for l in open(path) if l.strip()]
assert lines, "no NDJSON lines"
prev_seq = -1
for i, line in enumerate(lines):
    o = json.loads(line)
    assert o['v'] == 1, f"line {i}: bad version {o['v']!r}"
    assert o['node'] == 'utest', f"line {i}: bad node {o['node']!r}"
    assert 'ts_unix_ns' in o
    assert isinstance(o['seq'], (int, float))
    assert o['seq'] > prev_seq, f"line {i}: non-monotonic seq"
    prev_seq = o['seq']
    assert isinstance(o['interval_ms'], (int, float))
    assert isinstance(o.get('devices'), list)
    for d in o['devices']:
        assert 'pdev' in d
        assert isinstance(d.get('static'), dict)
        assert isinstance(d.get('dynamic'), dict)
        assert isinstance(d.get('processes'), list)
        for p in d['processes']:
            # Required process fields:
            assert 'pid' in p
            assert 'type' in p and p['type'] in ('graphic', 'compute', 'graphic_compute', 'unknown')
print(f"    schema check: {len(lines)} snapshot(s), seqs {lines[0] and json.loads(lines[0])['seq']}..{json.loads(lines[-1])['seq']}")
PYEOF

echo "==> 2. Consumer parses agent output (no SSH; KNVTOP_REMOTE_CMD bypass)"
KNVTOP_REMOTE_CMD="$KNVTOP --agent --label utest -d 1" \
  timeout 4s "$KNVTOP" --remote utest -s 2>"$WORKDIR/cons_err.log" \
  > "$WORKDIR/cons_out.json" || rc=$?

DEV_COUNT=$(python3 -c "import json; print(len(json.load(open('$WORKDIR/cons_out.json'))))" 2>/dev/null || echo 0)
echo "    consumer reported $DEV_COUNT device(s) total (local + remote)"

if [[ "$DEV_COUNT" -lt 2 ]]; then
  echo "FAIL: consumer should report >=2 devices (1 local + 1 remote), got $DEV_COUNT" >&2
  echo "--- consumer stderr ---" >&2
  cat "$WORKDIR/cons_err.log" >&2 || true
  exit 1
fi

# Verify both devices report sane fields.
python3 - "$WORKDIR/cons_out.json" <<'PYEOF'
import json, sys
devs = json.load(open(sys.argv[1]))
assert len(devs) >= 2
for d in devs:
    assert 'device_name' in d
    assert d['device_name']  # not empty
print(f"    OK: {[d['device_name'] for d in devs]}")
PYEOF

echo "==> All checks passed"
