#!/usr/bin/env bash

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
CONTROLLER="$ROOT_DIR/bin/controller"
RUNNER="$ROOT_DIR/bin/runner"
RESULTS="$ROOT_DIR/tmp/results.csv"

cleanup_ipc() {
  pkill -f "$CONTROLLER" >/dev/null 2>&1 || true
  pkill -f "$RUNNER" >/dev/null 2>&1 || true
  rm -f /tmp/so_g92_requests /tmp/so_g92_runner_* || true
}

build_project() {
  make clean > /dev/null
  make > /dev/null
}

run_case() {
  local policy="$1"
  local parallel="$2"
  local label="$3"

  cleanup_ipc
  rm -f "$ROOT_DIR/tmp/history.log"

  local start_ns end_ns wall_s avg_dur max_dur count
  start_ns="$(date +%s%N)"

  "$CONTROLLER" "$parallel" "$policy" &
  local controller_pid=$!

  "$RUNNER" -e 1 /bin/sleep 2 &
  local p1=$!
  "$RUNNER" -e 1 /bin/sleep 2 &
  local p2=$!
  "$RUNNER" -e 2 /bin/sleep 1 &
  local p3=$!
  "$RUNNER" -e 3 /bin/sleep 1 &
  local p4=$!

  wait "$p1" "$p2" "$p3" "$p4"

  "$RUNNER" -s >/dev/null
  wait "$controller_pid"

  end_ns="$(date +%s%N)"
  wall_s="$(awk -v s="$start_ns" -v e="$end_ns" 'BEGIN { printf "%.3f", (e-s)/1000000000 }')"

  if [[ -f "$ROOT_DIR/tmp/history.log" ]]; then
    count="$(wc -l < "$ROOT_DIR/tmp/history.log")"
    avg_dur="$(awk -F'duration=| exit=' '{sum+=$2} END {if (NR==0) print "0.000"; else printf "%.3f", sum/NR}' "$ROOT_DIR/tmp/history.log")"
    max_dur="$(awk -F'duration=| exit=' 'BEGIN{m=0} {if($2>m)m=$2} END {printf "%.3f", m}' "$ROOT_DIR/tmp/history.log")"
  else
    count="0"
    avg_dur="0.000"
    max_dur="0.000"
  fi

  echo "$label,$policy,$parallel,$count,$wall_s,$avg_dur,$max_dur" >> "$RESULTS"
  echo "[ok] $label policy=$policy parallel=$parallel wall=${wall_s}s"
}

run_case_mixed() {
  local policy="$1"
  local parallel="$2"
  local label="$3"

  cleanup_ipc
  rm -f "$ROOT_DIR/tmp/history.log"

  local start_ns end_ns wall_s avg_dur max_dur count
  start_ns="$(date +%s%N)"

  "$CONTROLLER" "$parallel" "$policy" &
  local controller_pid=$!

  "$RUNNER" -e 1 /bin/sleep 3 &
  local p1=$!
  "$RUNNER" -e 2 /bin/sleep 1 &
  local p2=$!
  "$RUNNER" -e 3 /bin/sleep 1 &
  local p3=$!
  "$RUNNER" -e 1 /bin/sleep 2 &
  local p4=$!
  "$RUNNER" -e 2 /bin/sleep 1 &
  local p5=$!
  "$RUNNER" -e 3 /bin/sleep 1 &
  local p6=$!

  wait "$p1" "$p2" "$p3" "$p4" "$p5" "$p6"

  "$RUNNER" -s >/dev/null
  wait "$controller_pid"

  end_ns="$(date +%s%N)"
  wall_s="$(awk -v s="$start_ns" -v e="$end_ns" 'BEGIN { printf "%.3f", (e-s)/1000000000 }')"

  if [[ -f "$ROOT_DIR/tmp/history.log" ]]; then
    count="$(wc -l < "$ROOT_DIR/tmp/history.log")"
    avg_dur="$(awk -F'duration=| exit=' '{sum+=$2} END {if (NR==0) print "0.000"; else printf "%.3f", sum/NR}' "$ROOT_DIR/tmp/history.log")"
    max_dur="$(awk -F'duration=| exit=' 'BEGIN{m=0} {if($2>m)m=$2} END {printf "%.3f", m}' "$ROOT_DIR/tmp/history.log")"
  else
    count="0"
    avg_dur="0.000"
    max_dur="0.000"
  fi

  echo "$label,$policy,$parallel,$count,$wall_s,$avg_dur,$max_dur" >> "$RESULTS"
  echo "[ok] $label policy=$policy parallel=$parallel wall=${wall_s}s"
}

echo "scenario,policy,parallel,commands,wall_seconds,avg_duration,max_duration" > "$RESULTS"

build_project

run_case fifo 1 fifo_p1
run_case fifo 2 fifo_p2
run_case fair 1 fair_p1
run_case fair 2 fair_p2
run_case_mixed fifo 2 fifo_mixed_p2
run_case_mixed fair 2 fair_mixed_p2

echo "Resultados em: $RESULTS"
