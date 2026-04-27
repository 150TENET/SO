/*
 * controller.c - Orquestrador central de execucoes concorrentes
 *
 * O controller eh o servidor que:
 *   1. Recebe pedidos de multiplos runners via FIFO global
 *   2. Classifica comandos em fila de espera (scheduled)
 *   3. Aplica politica de escalonamento (FIFO ou FAIR)
 *   4. Autoriza execucao quando recursos ficam livres
 *   5. Recebe notificacao de conclusao e liberta recursos
 *   6. Implementa logging e shutdown gracioso
 *
 * Arquitetura:
 *   - Single-threaded: processa pedidos sequencialmente
 *   - Asincronismo via FIFO: controller autoriza, runner executa em paralelo
 *   - Estado central: garante consistencia
 *   - Sem mutexes: apenas um processo escreve state
 */

#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define MAX_USERS 256

/*
 * Representa um comando enfileirado ou em execucao.
 * Contem metadados necessarios para rastreamento e logging.
 */
typedef struct {
    pid_t runner_pid;         /* PID do runner que submete */
    int user_id;              /* ID do utilizador (para fairness) */
    long command_id;          /* ID central, unico e monotonico */
    struct timeval submitted_at; /* Timestamp: quando controller recebeu REQ_EXEC */
} scheduled_command_t;

/*
 * Politica de escalonamento aplicada.
 * SCHED_FIFO: puro FIFO - sempre escolhe scheduled[0]
 * SCHED_FAIR: escolhe job de user com menor dispatch_count (round-robin por carga)
 */
typedef enum {
    SCHED_FIFO = 0,
    SCHED_FAIR = 1
} sched_policy_t;

/*
 * Entrada de rastreamento de despachos por utilizador.
 * Armazenada em user_dispatches[] para suportar FAIR scheduling.
 */
typedef struct {
    int user_id;
    int dispatch_count;  /* Quantas vezes este user foi autorizado */
} user_dispatch_t;

/*
 * Estado central mutavel do controller.
 * Single-threaded: sem necessidade de mutexes.
 * Contem todo o estado necessary para tomar decisions de escalonamento,
 * logging, e shutdown.
 */
typedef struct {
    int max_parallel;           /* Capacidade simultanea (jobs em executing <= isto) */
    int shutdown_requested;     /* Flag: shutdown ativado? (1=sim, 0=nao) */
    pid_t shutdown_runner_pid;  /* PID do runner que pediu shutdown (para resposta final) */
    sched_policy_t policy;      /* SCHED_FIFO ou SCHED_FAIR */
    int last_dispatched_user;   /* Historico (aux): ultimo user autorizado */
    
    /* Fila de espera */
    scheduled_command_t scheduled[MAX_QUEUE_ITEMS];
    int scheduled_count;        /* Quantos jobs em scheduled[] */
    
    /* Jobs em execucao */
    scheduled_command_t executing[MAX_QUEUE_ITEMS];
    int executing_count;        /* Quantos jobs em executing[] (<=max_parallel sempre) */
    
    /* Historico de fairness por user */
    user_dispatch_t user_dispatches[MAX_USERS];
    int user_dispatch_count;    /* Quantas entries preenchidas */
} controller_state_t;


/* Contador global de command_id para este processo controller.
 * Garante unicidade e ordem observavel. */
static long next_id = 1;

/*
 * generate_command_id: devolve proximo ID unico e incrementa.
 * Implementacao: return next_id++
 * Garantias: monotonicamente crescente, nunca 0, unico neste processo
 */
static long generate_command_id(void) {
    return next_id++;
}

/*
 * ensure_runtime_dirs: cria diretorio tmp para logs se nao existe.
 * Ignora EEXIST (ja existe eh sucesso).
 * Retorna: 0=sucesso, -1=erro
 */
static int ensure_runtime_dirs(void) {
    if (mkdir("tmp", 0777) == -1 && errno != EEXIST) {
        perror("mkdir tmp");
        return -1;
    }
    return 0;
}

/*
 * create_fifo_if_needed: cria FIFO em path se nao existe.
 * Ignora EEXIST (ja existe eh sucesso).
 * Retorna: 0=sucesso, -1=erro
 */
static int create_fifo_if_needed(const char *path) {
    if (mkfifo(path, 0666) == -1 && errno != EEXIST) {
        perror("mkfifo");
        return -1;
    }
    return 0;
}

/*
 * open_fifo: wrapper de open com perror automatico.
 * Retorna: fd>0=sucesso, -1=erro (com errno setado)
 */
static int open_fifo(const char *path, int flags) {
    int fd = open(path, flags);
    if (fd < 0) {
        perror("open fifo");
    }
    return fd;
}

/*
 * build_runner_fifo_path: constroi caminho /tmp/so_g92_runner_<pid>.
 * Usa snprintf com RUNNER_FIFO_TEMPLATE (macro definida em common.h).
 */
static void build_runner_fifo_path(pid_t pid, char *buffer, size_t buffer_len) {
    snprintf(buffer, buffer_len, RUNNER_FIFO_TEMPLATE, (int)pid);
}

/*
 * elapsed_seconds: calcula duracao em segundos entre dois timeval.
 * Utilizado em log_finished_command para registar tempo de execucao.
 * Retorna: double com ate 6 casas decimais (microsegundo)
 */
static double elapsed_seconds(const struct timeval *start, const struct timeval *end) {
    double seconds = (double)(end->tv_sec - start->tv_sec);
    double useconds = (double)(end->tv_usec - start->tv_usec) / 1000000.0;
    return seconds + useconds;
}

/* send_simple_to_runner: envia resposta simples (~140B) a runner especifico.
 * Abre FIFO privado, escreve simple_response_t, fecha.
 * Retorna: 0=sucesso, -1=erro
 */
static int send_simple_to_runner(pid_t runner_pid, const simple_response_t *response) {
    char fifo_path[4096];
    int fifo_fd;
    ssize_t n;

    build_runner_fifo_path(runner_pid, fifo_path, sizeof(fifo_path));
    fifo_fd = open_fifo(fifo_path, O_WRONLY);
    if (fifo_fd < 0) {
        return -1;
    }

    n = write(fifo_fd, response, sizeof(*response));
    close(fifo_fd);

    if (n != (ssize_t)sizeof(*response)) {
        perror("write runner fifo");
        return -1;
    }
    return 0;
}

/* send_query_to_runner: envia resposta de consulta (ate ~3KB) a runner especifico.
 * Identico a send_simple_to_runner mas para query_response_t (maior).
 * Retorna: 0=sucesso, -1=erro
 */
static int send_query_to_runner(pid_t runner_pid, const query_response_t *response) {
    char fifo_path[4096];
    int fifo_fd;
    ssize_t n;

    build_runner_fifo_path(runner_pid, fifo_path, sizeof(fifo_path));
    fifo_fd = open_fifo(fifo_path, O_WRONLY);
    if (fifo_fd < 0) {
        return -1;
    }

    n = write(fifo_fd, response, sizeof(*response));
    close(fifo_fd);

    if (n != (ssize_t)sizeof(*response)) {
        perror("write runner fifo");
        return -1;
    }
    return 0;
}

/* remove_scheduled_at: remove e devolve comando de scheduled[] por indice.
 * Faz shift dos elementos a direita. Complexidade: O(n).
 * Retorna: 0=sucesso, -1=erro (indice invalido)
 */
static int remove_scheduled_at(controller_state_t *state, int index, scheduled_command_t *out) {
    int i;

    if (index < 0 || index >= state->scheduled_count) {
        return -1;
    }

    *out = state->scheduled[index];
    for (i = index; i < state->scheduled_count - 1; i++) {
        state->scheduled[i] = state->scheduled[i + 1];
    }
    state->scheduled_count--;
    return 0;
}

/* append_executing: adiciona comando ao final de executing[] se houver espaco.
 * Operacao O(1). Retorna: 0=sucesso, -1=erro (executing[] cheio)
 */
static int append_executing(controller_state_t *state, const scheduled_command_t *command) {
    if (state->executing_count >= MAX_QUEUE_ITEMS) {
        return -1;
    }
    state->executing[state->executing_count++] = *command;
    return 0;
}

/* get_user_dispatch_count: retorna quantas vezes um user foi despachado.
 * Se user novo, retorna 0. Complexidade: O(user_dispatch_count).
 * Retorna: >= 0 (dispatch_count do user, 0 se user novo/inexistente)
 */
static int get_user_dispatch_count(const controller_state_t *state, int user_id) {
    int i;

    for (i = 0; i < state->user_dispatch_count; i++) {
        if (state->user_dispatches[i].user_id == user_id) {
            return state->user_dispatches[i].dispatch_count;
        }
    }
    return 0;
}

/* increment_user_dispatch: incrementa dispatch_count de um user.
 * Se user novo e ha espaco, cria entry. Completa O(user_dispatch_count).
 * Sem return: void
 */
static void increment_user_dispatch(controller_state_t *state, int user_id) {
    int i;

    for (i = 0; i < state->user_dispatch_count; i++) {
        if (state->user_dispatches[i].user_id == user_id) {
            state->user_dispatches[i].dispatch_count++;
            return;
        }
    }

    /* New user — add entry */
    if (state->user_dispatch_count < MAX_USERS) {
        state->user_dispatches[state->user_dispatch_count].user_id = user_id;
        state->user_dispatches[state->user_dispatch_count].dispatch_count = 1;
        state->user_dispatch_count++;
    }
}
/* next_scheduled_index: escolhe quale job de scheduled[] passa para executing.
 * FIFO: retorna sempre 0. FAIR: retorna index de job com user menos servido.
 * Retorna: >=0 (indice) ou -1 (erro/fila vazia)
 */
static int next_scheduled_index(const controller_state_t *state) {
    int i;
    int best;
    int best_dispatches;

    if (state->scheduled_count <= 0) {
        return -1;
    }

    if (state->policy == SCHED_FIFO) {
        return 0;
    }

    best = 0;
    best_dispatches = get_user_dispatch_count(state, state->scheduled[0].user_id);

    for (i = 1; i < state->scheduled_count; i++) {
        int d = get_user_dispatch_count(state, state->scheduled[i].user_id);

        if (d < best_dispatches) {
            best = i;
            best_dispatches = d;
        }
        /* On tie, FIFO order wins (earliest index = first arrived) */
    }

    return best;
}

/* log_finished_command: registra conclusao em tmp/history.log.
 * Formato: user=<id> command=<id> runner=<pid> duration=<segundos> exit=<status>
 * Retorna: 0=sucesso, -1=erro
 */
static int log_finished_command(const scheduled_command_t *command, int exit_status) {
    struct timeval finished_at;
    int fd;
    char buf[512];
    int len;

    if (gettimeofday(&finished_at, NULL) != 0) {
        perror("gettimeofday");
        return -1;
    }

    fd = open(HISTORY_LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0) {
        perror("open history");
        return -1;
    }

    len = snprintf(buf, sizeof(buf),
                   "user=%d command=%ld runner=%d duration=%.6f exit=%d\n",
                   command->user_id,
                   command->command_id,
                   (int)command->runner_pid,
                   elapsed_seconds(&command->submitted_at, &finished_at),
                   exit_status);
    if (len > 0) {
        write(fd, buf, (size_t)len);
    }
    close(fd);
    return 0;
}

/* find_executing_index: localiza job em executing[] por par (runner_pid, command_id).
 * Pesquisa linear. Complexidade: O(executing_count).
 * Retorna: >=0 (indice) ou -1 (nao encontrado)
 */
static int find_executing_index(const controller_state_t *state, pid_t runner_pid, long command_id) {
    int i;

    for (i = 0; i < state->executing_count; i++) {
        if (state->executing[i].runner_pid == runner_pid && state->executing[i].command_id == command_id) {
            return i;
        }
    }
    return -1;
}

/* remove_executing_at: remove e compacta job de executing[] por indice.
 * Complexidade: O(executing_count). Sem return: void
 */
static void remove_executing_at(controller_state_t *state, int index) {
    int i;

    for (i = index; i < state->executing_count - 1; i++) {
        state->executing[i] = state->executing[i + 1];
    }
    state->executing_count--;
}

/* send_query_result: constroi e envia snapshot de executing/scheduled como query_response_t.
 * Retorna: 0=sucesso, -1=erro
 */
static int send_query_result(pid_t runner_pid, const controller_state_t *state) {
    query_response_t response;
    int i;

    memset(&response, 0, sizeof(response));
    response.type = RESP_QUERY_RESULT;
    response.executing_count = state->executing_count;
    response.scheduled_count = state->scheduled_count;

    for (i = 0; i < state->executing_count; i++) {
        response.executing[i].user_id = state->executing[i].user_id;
        response.executing[i].command_id = state->executing[i].command_id;
    }

    for (i = 0; i < state->scheduled_count; i++) {
        response.scheduled[i].user_id = state->scheduled[i].user_id;
        response.scheduled[i].command_id = state->scheduled[i].command_id;
    }

    return send_query_to_runner(runner_pid, &response);
}

/* send_simple_response: constroi simple_response_t com seguranca e envia.
 * Usa strncpy seguro para error_message. Retorna: 0=sucesso, -1=erro
 */
static int send_simple_response(pid_t runner_pid, response_type_t type, long command_id, const char *error_message) {
    simple_response_t response;

    memset(&response, 0, sizeof(response));
    response.type = type;
    response.command_id = command_id;

    if (error_message != NULL) {
        strncpy(response.error_message, error_message, sizeof(response.error_message) - 1);
    }

    return send_simple_to_runner(runner_pid, &response);
}

/* schedule_dispatch: nucleo do algoritmo de escalonamento.
 * Loop: autoriza jobs de scheduled[] para executing[] enquanto houver espaco.
 * Se envio de RESP_ALLOW_EXECUTION falha, remove job de executing (evita ghost).
 * Retorna: 0=sucesso, -1=erro
 */
static int schedule_dispatch(controller_state_t *state) {
    while (!state->shutdown_requested &&
           state->executing_count < state->max_parallel &&
           state->scheduled_count > 0) {
        scheduled_command_t command;
        int idx;

        int scheduled_idx = next_scheduled_index(state);

        if (scheduled_idx < 0) {
            return -1;
        }

        if (remove_scheduled_at(state, scheduled_idx, &command) != 0) {
            return -1;
        }

        if (append_executing(state, &command) != 0) {
            send_simple_response(command.runner_pid,
                                 RESP_ERROR,
                                 command.command_id,
                                 "controller queue overflow");
            continue;
        }

        if (send_simple_response(command.runner_pid, RESP_ALLOW_EXECUTION, command.command_id, NULL) != 0) {
            idx = find_executing_index(state, command.runner_pid, command.command_id);
            if (idx >= 0) {
                remove_executing_at(state, idx);
            }
        } else {
            state->last_dispatched_user = command.user_id;
            /* Change #3: track dispatch count for round-robin */
            increment_user_dispatch(state, command.user_id);
        }
    }
    return 0;
}

/* handle_exec_request: processa REQ_EXEC (pedido de submissao).
 * Valida shutdown/fila cheia, gera command_id, faz timestamp, enfileira.
 * Chama schedule_dispatch para tentar autorizar imediatamente.
 * Retorna: 0=sucesso, -1=erro
 */
static int handle_exec_request(controller_state_t *state, const request_message_t *request) {
    scheduled_command_t command;

    if (state->shutdown_requested) {
        return send_simple_response(request->runner_pid,
                                    RESP_ERROR,
                                    0,
                                    "controller is shutting down");
    }

    if (state->scheduled_count >= MAX_QUEUE_ITEMS) {
        return send_simple_response(request->runner_pid,
                                    RESP_ERROR,
                                    0,
                                    "scheduler queue is full");
    }

    command.runner_pid = request->runner_pid;
    command.user_id = request->user_id;
    /* Change #4: controller assigns the command ID */
    command.command_id = generate_command_id();
    /* Change #2: controller timestamps on receipt */
    gettimeofday(&command.submitted_at, NULL);

    state->scheduled[state->scheduled_count++] = command;

    /* Change #1: no ACK sent — go straight to dispatch */
    return schedule_dispatch(state);
}


/* handle_finished_request: processa REQ_FINISHED (notificacao de conclusao).
 * Localiza job, registra em log, remove de executing, tenta despachar proximos.
 * Retorna: 0=sucesso, -1=erro (job nao encontrado)
 */
static int handle_finished_request(controller_state_t *state, const request_message_t *request) {
    int idx;

    idx = find_executing_index(state, request->runner_pid, request->command_id);
    if (idx < 0) {
        return -1;
    }

    log_finished_command(&state->executing[idx], request->exit_status);
    remove_executing_at(state, idx);
    return schedule_dispatch(state);
}

/* controller_can_exit: verifica se pode terminar graciosamente.
 * Condicoes: shutdown_requested=1 E scheduled_count=0 E executing_count=0
 * Retorna: 1=sim (pode sair), 0=nao (ha trabalho pendente)
 */
static int controller_can_exit(const controller_state_t *state) {
    if (!state->shutdown_requested) {
        return 0;
    }
    return state->scheduled_count == 0 && state->executing_count == 0;
}

/**
 * run_controller:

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
 */
int run_controller(int max_parallel, const char *sched_policy) {
    int request_fd;
    controller_state_t state;

    if (max_parallel <= 0) {
        write(STDERR_FILENO, "controller: parallel-commands must be >= 1\n", 44);
        return -1;
    }

    if (strcmp(sched_policy, "fifo") != 0 && strcmp(sched_policy, "fair") != 0) {
        write(STDERR_FILENO, "controller: supported policies are 'fifo' and 'fair'\n", 52);
        return -1;
    }

    memset(&state, 0, sizeof(state));
    state.max_parallel = max_parallel;
    state.shutdown_runner_pid = -1;
    state.last_dispatched_user = -1;
    state.policy = (strcmp(sched_policy, "fair") == 0) ? SCHED_FAIR : SCHED_FIFO;

    if (ensure_runtime_dirs() != 0) {
        return -1;
    }

    if (create_fifo_if_needed(REQUEST_FIFO_PATH) != 0) {
        return -1;
    }

    /* Change #6: O_RDWR keeps the FIFO open even when no writers are
     * connected, preventing read() from returning EOF (0). */
    request_fd = open_fifo(REQUEST_FIFO_PATH, O_RDWR);
    if (request_fd < 0) {
        unlink(REQUEST_FIFO_PATH);
        return -1;
    }

    while (1) {
        request_message_t request;
        ssize_t n;

        n = read(request_fd, &request, sizeof(request));

        if (n == 0) {
            continue;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("read request fifo");
            break;
        }
        if (n != (ssize_t)sizeof(request)) {
            continue;
        }

        switch (request.type) {
        case REQ_EXEC:
            handle_exec_request(&state, &request);
            break;
        case REQ_QUERY:
            send_query_result(request.runner_pid, &state);
            break;
        case REQ_SHUTDOWN:
            state.shutdown_requested = 1;
            state.shutdown_runner_pid = request.runner_pid;
            send_simple_response(request.runner_pid, RESP_SHUTDOWN_ACCEPTED, 0, NULL);
            break;
        case REQ_FINISHED:
            handle_finished_request(&state, &request);
            break;
        default:
            send_simple_response(request.runner_pid, RESP_ERROR, 0, "unknown request type");
            break;
        }

        if (controller_can_exit(&state)) {
            if (state.shutdown_runner_pid > 0) {
                send_simple_response(state.shutdown_runner_pid, RESP_CONTROLLER_EXITED, 0, NULL);
            }
            break;
        }
    }

    close(request_fd);
    unlink(REQUEST_FIFO_PATH);
    return 0;
}
