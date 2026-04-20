# Secao Tecnica (Controller-Runner)

## Arquitetura Controller/Runner + FIFOs

A solucao segue um modelo cliente-servidor com dois executaveis: `controller` (orquestrador) e `runner` (cliente/executor).
A comunicacao e feita por FIFOs nomeados:

- FIFO global de pedidos: `/tmp/so_g92_requests` (runner -> controller).
- FIFO privado por runner: `/tmp/so_g92_runner_<pid>` (controller -> runner).

Cada runner envia um pedido e fica a aguardar resposta no seu FIFO privado. O controller decide quando autorizar execucao e devolve o estado ao runner correto atraves do PID.

## Estruturas de Mensagem (common.h)

As mensagens estao definidas em `include/common.h`:

- `request_message_t`: tipo do pedido (`REQ_EXEC`, `REQ_QUERY`, `REQ_SHUTDOWN`, `REQ_FINISHED`), `runner_pid`, `user_id`, `command_id`, `exit_status`, timestamp de submissao.
- `response_message_t`: tipo da resposta (`RESP_ACK_SUBMITTED`, `RESP_ALLOW_EXECUTION`, `RESP_QUERY_RESULT`, `RESP_SHUTDOWN_ACCEPTED`, `RESP_CONTROLLER_EXITED`, `RESP_ERROR`), listas de comandos em execucao/espera e mensagem de erro.

Este protocolo permite correlacionar pedidos/respostas por PID e `command_id`.

## Fluxo Completo -e, -c, -s

- `runner -e <user-id> <cmd ...>`: submete pedido ao controller, aguarda autorizacao, executa comando e notifica conclusao.
- `runner -c`: pede ao controller lista de comandos em execucao e agendados.
- `runner -s`: pede terminacao do controller; o controller termina apenas depois de nao haver comandos pendentes.

## Politica de Escalonamento (fifo e fair)

- `fifo`: escalonamento por ordem de chegada.
- `fair`: quando possivel, evita despachar consecutivamente comandos do mesmo utilizador para melhorar justica.

A politica e escolhida no arranque do controller:

`./bin/controller <parallel-commands> <sched-policy>`

## Suporte de |, <, >, 2> sem system()/shell

O runner implementa parsing e execucao de pipelines/redirecoes com primitivas de SO:

- parsing de tokens (`|`, `<`, `>`, `2>`),
- criacao de pipes com `pipe()`,
- processos com `fork()`,
- ligacao de descritores com `dup2()`,
- execucao com `execvp()`.

Nao ha uso de `system()`, `popen()` nem `bash -c`.

## Resultados Experimentais

Fonte: `tests/results.csv` (gerado por `tests/benchmark.sh`).

| scenario       | policy | parallel | commands | wall_seconds | avg_duration | max_duration |
|----------------|--------|----------|----------|--------------|--------------|--------------|
| fifo_p1        | fifo   | 1        | 4        | 6.027        | 4.258        | 6.013        |
| fifo_p2        | fifo   | 2        | 4        | 3.021        | 2.505        | 3.008        |
| fair_p1        | fair   | 1        | 4        | 6.046        | 4.011        | 6.020        |
| fair_p2        | fair   | 2        | 4        | 3.017        | 2.504        | 3.006        |
| fifo_mixed_p2  | fifo   | 2        | 6        | 5.024        | 3.172        | 5.005        |
| fair_mixed_p2  | fair   | 2        | 6        | 5.021        | 3.172        | 5.007        |

## Limitacoes e Trabalho Futuro

1. **Colisoes de `command_id`**: O identificador e gerado com base no timestamp e PID. Em cenarios de submissao muito rapida (microsegundos) pelo mesmo processo, poderiam ocorrer colisoes. Uma solucao seria um contador atomico no controller.
2. **Tamanho de `response_message_t`**: A struct inclui arrays `executing[128]` e `scheduled[128]` (~3 KB), mesmo em respostas simples como `RESP_ACK_SUBMITTED`. Poderia ser optimizado com um union ou structs separadas por tipo de resposta.
3. **Ausencia de timeout no runner FIFO**: Se o controller morrer apos o runner enviar o pedido, o runner fica bloqueado em `read()` indefinidamente. Poderia ser resolvido com `poll()` ou `select()` com timeout.
4. **Tokenizacao simples de comandos**: O split por espacos nao suporta quoting (e.g., argumentos com espacos protegidos por aspas). Para o ambito do projeto e suficiente, mas seria uma extensao natural.
5. **Persistencia do historico**: O ficheiro `history.log` cresce sem limite. Em producao, deveria haver rotacao ou truncatura periodica.

## Conclusao Objetiva (5-8 linhas)

1. O paralelismo do controller (de 1 para 2 comandos) reduz significativamente o tempo total de resposta nos cenarios testados.
2. A politica `fair` melhora a distribuicao de despacho por utilizador, reduzindo risco de monopolizacao por um unico user em fila.
3. Nos cenarios medidos, `fifo` e `fair` tiveram tempos globais muito proximos, com diferencas pequenas de wall-time.
4. O principal ganho observado vem do grau de paralelizacao, mais do que da politica em si, para este conjunto de cargas.
5. O custo da politica `fair` e baixo: mantem desempenho semelhante e melhora previsibilidade de atendimento por utilizador.
6. O suporte nativo de pipes/redirecoes no runner amplia funcionalidade sem depender de shell, mantendo controlo de processos e IPC ao nivel do SO.
