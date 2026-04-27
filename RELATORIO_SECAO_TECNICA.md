# Secao Tecnica Detalhada - Projeto Controller/Runner

## 1. Objetivo e Visao Geral

Este documento descreve de forma extensiva como o codigo funciona, incluindo detalhes de IPC, escalonamento, parsing de comandos, sincronizacao implicita, fluxo de execucao, corner-cases e limitacoes.

O sistema implementa um modelo cliente-servidor com dois executaveis:

- controller: processo central que recebe pedidos, gere fila de espera e autoriza execucao.
- runner: cliente que submete pedidos, executa comandos quando autorizado e devolve estado final.

Comunicacao entre processos:

- FIFO global (runner -> controller): /tmp/so_g92_requests
- FIFO privado por runner (controller -> runner): /tmp/so_g92_runner_<pid>

Consequencia arquitetural importante: o controller nunca executa comandos de shell diretamente. Ele apenas arbitra concorrencia e politicas; quem executa efetivamente e sempre o runner que submeteu o pedido.

## 2. Contrato de Comunicacao (include/common.h)

### 2.1 Constantes estruturais

- REQUEST_FIFO_PATH: nome do FIFO global de pedidos.
- RUNNER_FIFO_TEMPLATE: template do FIFO privado por PID.
- HISTORY_LOG_PATH: ficheiro de historico das execucoes finalizadas.
- MAX_QUEUE_ITEMS: limite maximo da fila scheduled e da lista executing.

### 2.2 Pedidos (runner -> controller)

Enum request_type_t:

- REQ_EXEC: pedido de submissao de comando para execucao.
- REQ_QUERY: pedido de consulta do estado atual.
- REQ_SHUTDOWN: pedido de encerramento do controller.
- REQ_FINISHED: notificacao de comando concluido.

Struct request_message_t:

- type: tipo do pedido.
- runner_pid: PID do runner emissor.
- user_id: identificador logico de utilizador (relevante em REQ_EXEC/REQ_FINISHED).
- command_id: usado em REQ_FINISHED para identificar comando concluido.
- exit_status: codigo final de saida do comando (em REQ_FINISHED).

Nota de protocolo: o runner nao define command_id em submissao REQ_EXEC. O command_id e atribuido centralmente pelo controller, evitando colisoes e mantendo sequencia global.

### 2.3 Respostas (controller -> runner)

Enum response_type_t:

- RESP_ALLOW_EXECUTION: runner autorizado a executar.
- RESP_QUERY_RESULT: resposta para pedido de consulta.
- RESP_SHUTDOWN_ACCEPTED: controller aceitou pedido de shutdown.
- RESP_CONTROLLER_EXITED: controller terminou definitivamente.
- RESP_ERROR: erro funcional/protocolar.

O protocolo usa dois formatos de resposta:

1. simple_response_t

- type
- command_id
- error_message[128]

2. query_response_t

- type
- executing_count
- scheduled_count
- executing[MAX_QUEUE_ITEMS] de command_info_t (user_id, command_id)
- scheduled[MAX_QUEUE_ITEMS] de command_info_t

Vantagem desta separacao: respostas simples continuam compactas; apenas consultas carregam a estrutura grande.

## 3. Arranque e Build

Compilacao via Makefile:

- objeto por fonte em obj/
- binarios finais em bin/controller e bin/runner
- atalhos simbolicos em raiz: ./controller e ./runner

Comandos:

- make clean && make
- ./bin/controller <parallel-commands> <sched-policy>
- ./bin/runner -e <user-id> <command> [args...]
- ./bin/runner -c
- ./bin/runner -s

## 4. Entry Points

### 4.1 src/controller_main.c

main:

- valida argc == 3
- converte argv[1] para long (max_parallel)
- valida numero positivo
- chama run_controller((int)max_parallel, argv[2])

Ponto relevante: validacao de policy textual fica dentro de run_controller.

### 4.2 src/runner_main.c

main:

- delega completamente para run_runner(argc, argv)

Design limpo: toda a logica funcional do runner esta isolada em runner.c.

## 5. Controller em detalhe (src/controller.c)

### 5.1 Estruturas internas

scheduled_command_t:

- runner_pid
- user_id
- command_id
- submitted_at (timestamp de rececao no controller)

sched_policy_t:

- SCHED_FIFO
- SCHED_FAIR

user_dispatch_t:

- user_id
- dispatch_count

controller_state_t agrega todo o estado mutavel:

- max_parallel: limite simultaneo de execucoes
- shutdown_requested: flag de shutdown em progresso
- shutdown_runner_pid: quem pediu shutdown, para receber resposta final
- policy: fifo/fair
- last_dispatched_user: armazenado, mas atualmente sem impacto direto na escolha
- scheduled[] + scheduled_count: fila de espera
- executing[] + executing_count: comandos autorizados e ainda nao finalizados
- user_dispatches[] + user_dispatch_count: historico de despachos por utilizador

Nuance: o controller e single-threaded, portanto estas estruturas nao requerem mutexes.

### 5.2 Funcoes auxiliares de baixo nivel

generate_command_id:

- devolve next_id e incrementa contador global
- monotonicamente crescente por processo controller

ensure_runtime_dirs:

- cria pasta tmp se necessario (mkdir)
- ignora EEXIST

create_fifo_if_needed:

- cria FIFO se nao existir
- ignora EEXIST

open_fifo:

- encapsula open e centraliza perror

build_runner_fifo_path:

- produz caminho /tmp/so_g92_runner_<pid>

elapsed_seconds:

- calcula duracao em segundos entre timeval start/end
- usado no log historico

### 5.3 Envio de respostas

send_simple_to_runner:

- abre FIFO privado do runner com O_WRONLY
- escreve simple_response_t inteiro
- fecha FIFO
- valida escrita completa

send_query_to_runner:

- igual ao anterior, mas escreve query_response_t

Nuance de robustez: o envio pode falhar se o runner ja tiver fechado ou removido FIFO. Codigo retorna -1 e camadas superiores decidem como tratar.

### 5.4 Manipulacao de filas em memoria

remove_scheduled_at:

- remove elemento por indice da fila scheduled
- faz shift para compactar vetor

append_executing:

- adiciona comando ao vetor executing se houver espaco

find_executing_index:

- pesquisa por par (runner_pid, command_id)

remove_executing_at:

- remove da lista executing por shift

Complexidade:

- as operacoes de remove/pesquisa sao O(n)
- para MAX_QUEUE_ITEMS=128 e aceitavel no contexto academico

### 5.5 Estado FAIR por utilizador

get_user_dispatch_count:

- devolve quantas vezes um user ja foi despachado
- se user inexistente, devolve 0

increment_user_dispatch:

- incrementa contador do user
- se user novo, cria entrada em user_dispatches

Limite: MAX_USERS=256. Se ultrapassar, novos users deixam de ser registados no mapa e fairness passa a degradar (mas sem crash).

### 5.6 Escolha do proximo comando

next_scheduled_index:

- se policy fifo: devolve indice 0
- se policy fair:
	- escolhe comando cujo user tem menor dispatch_count
	- em empate, preserva ordem de chegada (menor indice)

Interpretacao correta do FAIR implementado:

- nao e round-robin estrito por ordem circular de users
- e fair por carga historica acumulada de despachos
- privilegia users menos servidos ao longo do tempo

### 5.7 Logging de finalizacao

log_finished_command:

- obtem timestamp atual
- calcula duracao desde submitted_at
- escreve linha em tmp/history.log

Formato:

- user=<id> command=<id> runner=<pid> duration=<segundos> exit=<status>

Nuance: duration mede do momento em que o controller recebeu/submeteu ao scheduler ate finalizacao, logo inclui espera em fila + execucao real.

### 5.8 Montagem de respostas de consulta

send_query_result:

- preenche query_response_t com snapshot de executing e scheduled
- envia para runner requisitante

Observacao: como o controller e single-threaded, snapshot e consistente no instante de processamento do REQ_QUERY.

### 5.9 Wrapper de resposta simples

send_simple_response:

- preenche simple_response_t
- copia mensagem de erro com strncpy seguro
- delega envio

### 5.10 Core do escalonamento

schedule_dispatch:

Loop enquanto:

- shutdown ainda nao foi pedido
- existe capacidade livre (executing_count < max_parallel)
- ha comandos em espera (scheduled_count > 0)

Passos por iteracao:

1. Escolhe indice via next_scheduled_index.
2. Remove comando da fila scheduled.
3. Insere em executing.
4. Envia RESP_ALLOW_EXECUTION ao runner correto.
5. Se envio falhar: remove de executing para nao deixar fantasma.
6. Se envio tiver sucesso: atualiza last_dispatched_user e incrementa contador fairness.

Nuance critica: controller nunca dispara processo filho local. A autorizacao e assincrona por mensagem; a execucao acontece no processo runner.

### 5.11 Tratamento de submissao

handle_exec_request:

- se shutdown ativo: responde RESP_ERROR
- se fila cheia: responde RESP_ERROR
- cria scheduled_command_t
- atribui command_id centralizado
- faz timestamp submitted_at no controller
- enfileira em scheduled
- chama schedule_dispatch

Importante: nao existe ACK intermediario de submitted. O proprio RESP_ALLOW_EXECUTION atua como resposta valida e transporta command_id oficial.

### 5.12 Tratamento de conclusao

handle_finished_request:

- procura entrada correspondente em executing
- se nao encontrar: retorna -1 (pedido inconsistente/tardio)
- faz log de fim
- remove de executing
- tenta despachar novos comandos

### 5.13 Condicao de saida limpa

controller_can_exit:

- so permite terminar quando:
	- shutdown_requested == 1
	- scheduled_count == 0
	- executing_count == 0

Isto garante semantica graceful: nao abandona comandos em curso.

### 5.14 Loop principal do controller

run_controller:

1. valida max_parallel > 0.
2. valida policy em {fifo,fair}.
3. inicializa state.
4. garante pasta tmp.
5. cria FIFO global REQUEST_FIFO_PATH.
6. abre FIFO global com O_RDWR.

Racional de O_RDWR no FIFO global:

- evita que read retorne EOF (0) quando nao ha writers conectados
- mantem endpoint de escrita aberto pelo proprio processo

Loop infinito de processamento:

- read(request_fd, &request, sizeof(request))
- trata EINTR
- ignora mensagens truncadas
- dispatch por switch(request.type):
	- REQ_EXEC -> handle_exec_request
	- REQ_QUERY -> send_query_result
	- REQ_SHUTDOWN -> ativa shutdown, guarda pid emissor, responde accepted
	- REQ_FINISHED -> handle_finished_request
	- default -> RESP_ERROR
- apos cada pedido: verifica controller_can_exit
	- se pode sair, envia RESP_CONTROLLER_EXITED ao runner que pediu shutdown
	- quebra loop

Fecho:

- close(request_fd)
- unlink(REQUEST_FIFO_PATH)

## 6. Runner em detalhe (src/runner.c)

### 6.1 Estrutura parsed_command_t

Representa um comando ja parseado:

- argv[] e argc
- input_file para <
- output_file para >
- error_file para 2>

Cada elemento de pipeline tem a sua propria struct parsed_command_t.

### 6.2 Infra de FIFO e pedidos

open_fifo:

- wrapper de open com perror

build_runner_fifo_path:

- gera caminho privado com PID atual

send_request:

- abre FIFO global do controller com O_WRONLY | O_NONBLOCK
- se ENXIO/ENOENT: controller nao esta ativo
- escreve request_message_t completo

Decisao importante: O_NONBLOCK evita bloqueio indefinido ao abrir um FIFO sem leitor.

create_runner_fifo:

- cria FIFO privado por PID
- se ja existir, remove e recria

Vantagem: evita lixo residual de execucoes anteriores com mesmo PID reutilizado tardiamente.

### 6.3 Rececao de respostas

wait_simple_response:

- le exactly sizeof(simple_response_t)

wait_query_response:

- le exactly sizeof(query_response_t)

Nuance: qualquer leitura parcial e tratada como erro (-1), assumindo contrato de escrita atomica por mensagem inteira.

### 6.4 Impressao da consulta

print_query_result:

- imprime bloco Executing
- imprime bloco Scheduled
- cada linha: user-id X - command-id Y

### 6.5 Parsing de operadores de redirecao

parse_redirection_token:

Reconhece:

- forma separada: <, >, 2>
- forma inline: <ficheiro, >ficheiro, 2>ficheiro

Retorna:

- op identificado
- path inline quando aplicavel

### 6.6 Parsing da linha para pipeline

parse_command_tokens:

- percorre tokens da linha
- divide comandos por |
- captura redirecoes por comando
- valida limites MAX_PIPE_CMDS e MAX_CMD_ARGS

Regras praticas:

- pipe sem comando antes/depois gera erro sintatico
- multiplas redirecoes do mesmo tipo no mesmo comando sobrescrevem o ficheiro anterior (ultima vence)

### 6.7 Aplicacao de redirecoes

apply_redirections:

- abre ficheiros de redirecao
- dup2 para stdin/stdout/stderr
- fecha descritores temporarios

Falhas tipicas:

- ficheiro inexistente no input
- permissoes insuficientes
- erros de dup2

### 6.8 Execucao de pipeline

run_pipeline:

1. parse de tokens para vetor commands[]
2. para cada comando i:
	 - cria pipe se nao for ultimo
	 - fork
	 - filho:
		 - liga stdin ao pipe anterior (se existir)
		 - liga stdout ao pipe seguinte (se existir)
		 - aplica redirecoes do proprio comando
		 - execvp
	 - pai:
		 - fecha descritores nao usados
3. espera todos os filhos com waitpid
4. devolve status final do ultimo comando

Semantica importante: exit status devolvido corresponde ao ultimo estagio do pipeline, coerente com comportamento habitual de shells sem pipefail.

### 6.9 Execucao e notificacao ao controller

run_command_and_notify:

- imprime mensagem de inicio
- conta argc dos tokens
- executa pipeline
- normaliza erro negativo para exit_status=1
- envia REQ_FINISHED com user_id, command_id e exit_status
- imprime mensagem de fim

Se nao conseguir enviar REQ_FINISHED, devolve -1 para indicar falha de comunicacao.

### 6.10 Modo -e (submeter e executar)

mode_execute:

1. valida comando nao vazio
2. cria FIFO privado
3. abre FIFO privado com O_RDWR
4. monta REQ_EXEC (sem command_id)
5. envia para controller
6. loop de espera por simple_response_t:
	 - RESP_ALLOW_EXECUTION:
		 - recebe command_id oficial
		 - imprime submitted
		 - executa comando
		 - notifica fim
		 - fecha/remover FIFO e retorna status
	 - RESP_ERROR:
		 - imprime erro textual vindo do controller
		 - fecha/remover FIFO e retorna -1

Observacao: o runner so executa o comando apos autorizacao explicita do controller, implementando controlo central de paralelismo.

### 6.11 Modo -c (consulta)

mode_query:

- cria FIFO privado
- envia REQ_QUERY
- aguarda query_response_t
- se tipo correto, imprime executing/scheduled
- fecha/remover FIFO

### 6.12 Modo -s (shutdown)

mode_shutdown:

- cria FIFO privado
- envia REQ_SHUTDOWN
- imprime mensagens de progresso
- espera ate receber RESP_CONTROLLER_EXITED
- fecha/remover FIFO

Semantica: pedido de shutdown e aceite cedo, mas terminacao real do controller so ocorre quando nao ha comandos ativos ou enfileirados.

### 6.13 Parsing de argumentos CLI

parse_user_id:

- usa strtol com validacao completa
- recusa strings invalidas e overflow de int

tokenize_command_args:

- junta argv em string unica com espacos
- valida tamanho maximo MAX_CMD_LINE
- tokeniza por espaco/tab via strtok

Limitacao conhecida: nao suporta quoting avancado (aspas escapadas, backslash semantico de shell, etc.).

### 6.14 Dispatcher principal do runner

run_runner:

- valida uso minimo
- -e: valida user_id, tokeniza comando, chama mode_execute
- -c: chama mode_query
- -s: chama mode_shutdown
- default: imprime usage

## 7. Fluxos completos de vida

### 7.1 Fluxo de execucao (-e)

1. runner cria FIFO privado e envia REQ_EXEC.
2. controller recebe, atribui command_id e enfileira.
3. scheduler decide quando despachar.
4. controller envia RESP_ALLOW_EXECUTION(command_id).
5. runner executa pipeline/execvp.
6. runner envia REQ_FINISHED(exit_status).
7. controller remove de executing, regista em history.log e despacha proximos.

### 7.2 Fluxo de consulta (-c)

1. runner envia REQ_QUERY.
2. controller tira snapshot de executing/scheduled.
3. controller envia query_response_t.
4. runner apresenta estado no terminal.

### 7.3 Fluxo de encerramento (-s)

1. runner envia REQ_SHUTDOWN.
2. controller marca shutdown_requested=1 e responde accepted.
3. controller para de autorizar novas execucoes de fila.
4. quando executing e scheduled ficam vazios, envia RESP_CONTROLLER_EXITED.
5. runner de shutdown termina.

## 8. Nuances tecnicas importantes

### 8.1 Porque O_RDWR nos FIFOs de leitura

Tanto controller como runner abrem os FIFOs de rececao com O_RDWR para evitar EOF espurio quando nao existe writer conectado naquele instante.

Sem isso, read poderia devolver 0 e obrigar a logica extra de reabertura/reconexao.

### 8.2 Atomicidade de mensagens em FIFO

As structs sao pequenas o suficiente para, tipicamente, caber em PIPE_BUF e manter atomicidade de write por mensagem inteira. Ainda assim, o codigo valida tamanho lido/escrito para proteger contra leituras truncadas.

### 8.3 Ordem e fairness

- fifo: estritamente por ordem de chegada.
- fair atual: minimiza desigualdade de total de despachos por user.

Nao existe preempcao de comandos em curso. A fairness atua apenas no momento de escolher qual comando pendente passa a executar.

### 8.4 Resiliencia a falhas de cliente

Se um runner morrer antes de ler resposta, send_simple_to_runner/send_query_to_runner podem falhar. O scheduler remove entrada de executing se falhar envio de autorizacao, evitando leak logico.

### 8.5 Semaforo implicito de capacidade

executing_count funciona como contador de recursos em uso; max_parallel define capacidade total. O while de schedule_dispatch drena fila enquanto houver vagas.

## 9. Scripts de teste e avaliacao

### 9.1 tests/test_all.sh

Script de integracao funcional com:

- limpeza de estado antigo
- execucao de comandos basicos
- teste de redirecoes e pipes
- teste de query -c com comandos concorrentes
- teste de fairness com filas mistas
- teste de shutdown limpo

### 9.2 tests/benchmark.sh

Script de avaliacao de performance:

- executa cenarios fifo/fair e parallel=1/2
- mede wall-clock total
- analisa history.log para medias e maximos de duration
- grava CSV em tests/results.csv

Valor para relatorio: permite comparar impacto de paralelismo e politica de escalonamento com dados repetiveis.

## 10. Inconsistencias corrigidas neste documento

Relatorio anterior mencionava elementos que ja nao existem no codigo atual, como:

- response_message_t monolitica
- RESP_ACK_SUBMITTED
- command_id gerado no runner

Estado real atual:

- resposta separada em simple_response_t e query_response_t
- sem ACK de submitted
- command_id gerado no controller

## 11. Limitacoes atuais (reais)

1. Nao ha timeout de espera em leitura de FIFO no runner (pode bloquear indefinidamente em casos patologicos).
2. Parsing de comandos usa tokenizacao simples por whitespace (sem quoting completo de shell).
3. Estruturas de fila sao arrays fixos O(n) para remocao/busca; escala limitada por MAX_QUEUE_ITEMS.
4. Historico cresce indefinidamente sem rotacao.
5. Mapa de fairness tem limite MAX_USERS.

## 12. Melhorias tecnicas recomendadas

1. Introduzir poll/select com timeout em wait_simple_response e wait_query_response.
2. Implementar parser com suporte a aspas/escape (ou integrar biblioteca de parsing de shell segura).
3. Migrar filas para estruturas dinamicas (lista ligada + indice hash para executing).
4. Rotacao de logs por tamanho/data.
5. Confirmacao explicita de REQ_SHUTDOWN com estado progressivo (accepted, draining, exited).
6. Endurecer validacao de consistencia entre pedidos REQ_FINISHED e estado interno para auditoria.

## 13. Conclusao objetiva para defesa

1. O projeto implementa corretamente um orquestrador de execucoes concorrentes via IPC por FIFOs nomeados.
2. A separacao controller/runner simplifica responsabilidades: decisao central de escalonamento e execucao distribuida por cliente.
3. A politica fair atual melhora equidade de atendimento por user sem custo elevado de complexidade.
4. O suporte a pipelines e redirecoes no runner demonstra dominio de fork, pipe, dup2 e execvp sem depender de shell externa.
5. O desenho atual e robusto para o escopo academico e suficientemente extensivel para evolucoes de tolerancia a falhas e escalabilidade.

## 14. Nota para exportar em PDF

Este ficheiro Markdown foi estruturado para exportacao direta para PDF (por exemplo, via extensao Markdown PDF no VS Code ou via Pandoc).
