# Projeto_SO_G92

## Build

```bash
make clean && make
```

## Execucao

Iniciar controller:

```bash
./bin/controller <parallel-commands> <sched-policy>
```

Politicas suportadas:

- `fifo`: ordem de chegada.
- `fair`: tenta alternar entre utilizadores quando ha pedidos em espera.

Submeter comando:

```bash
./bin/runner -e <user-id> <command> [args...]
```

Consultar:

```bash
./bin/runner -c
```

Shutdown:

```bash
./bin/runner -s
```

## Operadores Suportados No Runner

O runner suporta `|`, `<`, `>`, `2>` sem usar `system()` ou `bash -c`.

Exemplos:

```bash
./bin/runner -e 1 cat /etc/passwd \| wc -l
./bin/runner -e 1 grep root /etc/passwd \> out.txt
./bin/runner -e 1 cat \< input.txt
./bin/runner -e 1 ls /naoexiste 2\> err.txt
```

Nota: no shell interativo, os operadores precisam de escape (`\|`, `\>`, `\<`) para serem passados ao runner.

## Avaliacao Experimental

Script automatizado:

```bash
bash tests/benchmark.sh
```

O script corre cenarios com politicas/configuracoes diferentes e grava `tests/results.csv`.
Isto ajuda a discutir eficiencia e impacto de paralelizacao no relatorio.