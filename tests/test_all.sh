#!/usr/bin/env bash

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
CONTROLLER="$ROOT_DIR/bin/controller"
RUNNER="$ROOT_DIR/bin/runner"

cleanup_ipc() {
	pkill -f "$CONTROLLER" >/dev/null 2>&1 || true
	pkill -f "$RUNNER" >/dev/null 2>&1 || true
	rm -f /tmp/so_g92_requests /tmp/so_g92_runner_* || true
}

assert_contains() {
	local needle="$1"
	local haystack_file="$2"

	if ! grep -Fq "$needle" "$haystack_file"; then
		echo "[FAIL] expected to find: $needle" >&2
		echo "--- file: $haystack_file ---" >&2
		cat "$haystack_file" >&2
		exit 1
	fi
}

assert_file_equals() {
	local expected="$1"
	local file_path="$2"

	if [[ "$(cat "$file_path")" != "$expected" ]]; then
		echo "[FAIL] unexpected content in $file_path" >&2
		echo "expected: $expected" >&2
		echo "actual:" >&2
		cat "$file_path" >&2
		exit 1
	fi
}

cleanup_ipc
make clean > /dev/null
make > /dev/null
rm -f "$ROOT_DIR/tmp/history.log" "$ROOT_DIR/tests/results.csv"
trap 'cleanup_ipc' EXIT

echo "========================================="
echo "1. Iniciar o controller"
echo "========================================="
"$CONTROLLER" 2 fair > "$ROOT_DIR/tmp/controller.out" 2> "$ROOT_DIR/tmp/controller.err" &
CONTROLLER_PID=$!
sleep 1

echo "========================================="
echo "2. Execução simples e mensagem submitted/executing/finished"
echo "========================================="
SIMPLE_OUT="$ROOT_DIR/tmp/simple.out"
"$RUNNER" -e 1 echo "Teste basico concluido" > "$SIMPLE_OUT" 2>&1
assert_contains "[runner] command" "$SIMPLE_OUT"
assert_contains "submitted" "$SIMPLE_OUT"
assert_contains "executing command" "$SIMPLE_OUT"
assert_contains "Teste basico concluido" "$SIMPLE_OUT"
assert_contains "finished" "$SIMPLE_OUT"

echo "========================================="
echo "3. Aspas e tokenização"
echo "========================================="
QUOTED_OUT="$ROOT_DIR/tmp/quoted.out"
"$RUNNER" -e 1 "echo Teste com aspas concluido" > "$QUOTED_OUT" 2>&1
assert_contains "Teste com aspas concluido" "$QUOTED_OUT"

echo "========================================="
echo "4. Redirecionamentos e pipes"
echo "========================================="
printf 'linha 1\nlinha 2\nlinha 3\n' > "$ROOT_DIR/tmp/teste_linhas.txt"
"$RUNNER" -e 4 "wc -l < $ROOT_DIR/tmp/teste_linhas.txt > $ROOT_DIR/tmp/resultado_wc.txt" > "$ROOT_DIR/tmp/wc.out" 2>&1
assert_file_equals "3" "$ROOT_DIR/tmp/resultado_wc.txt"
PIPE_OUT="$ROOT_DIR/tmp/pipe.out"
"$RUNNER" -e 2 "echo abc | wc -c" > "$PIPE_OUT" 2>&1
assert_contains "executing command" "$PIPE_OUT"

ERR_OUT="$ROOT_DIR/tmp/err.out"
"$RUNNER" -e 5 "ls ficheiro_nao_existe 2> $ROOT_DIR/tmp/erros_ls.txt" > "$ERR_OUT" 2>&1 || true
if [[ ! -s "$ROOT_DIR/tmp/erros_ls.txt" ]]; then
	echo "[FAIL] expected stderr redirection file to be non-empty" >&2
	exit 1
fi

echo "========================================="
echo "5. Consulta de comandos em execução e em espera"
echo "========================================="
"$RUNNER" -e 1 "sleep 2" > "$ROOT_DIR/tmp/sleep1.out" 2>&1 &
P1=$!
"$RUNNER" -e 2 "sleep 2" > "$ROOT_DIR/tmp/sleep2.out" 2>&1 &
P2=$!
"$RUNNER" -e 3 "sleep 2" > "$ROOT_DIR/tmp/sleep3.out" 2>&1 &
P3=$!
sleep 0.5
QUERY_OUT="$ROOT_DIR/tmp/query.out"
"$RUNNER" -c > "$QUERY_OUT" 2>&1
assert_contains "Executing" "$QUERY_OUT"
assert_contains "Scheduled" "$QUERY_OUT"
assert_contains "user-id" "$QUERY_OUT"
wait "$P1" "$P2" "$P3"

echo "========================================="
echo "6. Fair scheduling e limite de paralelismo"
echo "========================================="
"$RUNNER" -s > "$ROOT_DIR/tmp/shutdown1.out" 2>&1 || true
wait "$CONTROLLER_PID" 2>/dev/null || true

"$CONTROLLER" 1 fair > "$ROOT_DIR/tmp/controller2.out" 2> "$ROOT_DIR/tmp/controller2.err" &
CONTROLLER_PID=$!
sleep 1

"$RUNNER" -e 9 "sleep 3" > "$ROOT_DIR/tmp/fair_sleep.out" 2>&1 &
P1=$!
sleep 0.2
"$RUNNER" -e 1 "echo [U1-A]" > "$ROOT_DIR/tmp/u1a.out" 2>&1 &
P2=$!
"$RUNNER" -e 1 "echo [U1-B]" > "$ROOT_DIR/tmp/u1b.out" 2>&1 &
P3=$!
"$RUNNER" -e 2 "echo [U2-A]" > "$ROOT_DIR/tmp/u2a.out" 2>&1 &
P4=$!
"$RUNNER" -e 1 "echo [U1-C]" > "$ROOT_DIR/tmp/u1c.out" 2>&1 &
P5=$!
"$RUNNER" -e 3 "echo [U3-A]" > "$ROOT_DIR/tmp/u3a.out" 2>&1 &
P6=$!

sleep 0.5
QUERY_OUT2="$ROOT_DIR/tmp/query2.out"
"$RUNNER" -c > "$QUERY_OUT2" 2>&1
assert_contains "Executing" "$QUERY_OUT2"
assert_contains "Scheduled" "$QUERY_OUT2"

wait "$P1" "$P2" "$P3" "$P4" "$P5" "$P6"

if [[ ! -f "$ROOT_DIR/tmp/history.log" ]]; then
	echo "[FAIL] history.log was not created" >&2
	exit 1
fi
assert_contains "user=" "$ROOT_DIR/tmp/history.log"
assert_contains "command=" "$ROOT_DIR/tmp/history.log"
assert_contains "duration=" "$ROOT_DIR/tmp/history.log"

"$RUNNER" -s > "$ROOT_DIR/tmp/shutdown2.out" 2>&1
wait "$CONTROLLER_PID"

assert_contains "controller exited" "$ROOT_DIR/tmp/shutdown2.out"

echo "All shell tests passed."
