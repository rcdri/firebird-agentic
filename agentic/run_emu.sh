#!/bin/sh
# run_emu.sh SNAPSHOT CMDFILE LOG MARKER [TIMEOUT]  - run fbctl until MARKER appears in LOG (emu.py is the more convenient way)
SNAP=$1; CMDS=$2; LOG=$3; MARK=$4; T=${5:-240}
"${FBCTL:-$(cd "$(dirname "$0")/../headless" && pwd)/fbctl}" --snapshot "$SNAP" --cmds "$CMDS" > "$LOG" 2>&1 &
PID=$!
i=0
while [ $i -lt $T ]; do
  if grep -q "$MARK" "$LOG" 2>/dev/null; then break; fi
  if ! kill -0 $PID 2>/dev/null; then break; fi
  sleep 1; i=$((i+1))
done
kill $PID 2>/dev/null
wait $PID 2>/dev/null
grep -E "^\[|^> " "$LOG" | tail -40
