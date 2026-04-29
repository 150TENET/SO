#ifndef COMMON_H
#define COMMON_H

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>


#include <sys/time.h>
#include <limits.h>
#include <sys/types.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define MAX_PIPE_CMDS 16
#define MAX_CMD_ARGS 64
#define MAX_CMD_LINE 4096

// nome do FIFO global de pedidos do runner para o controller
#define REQUEST_FIFO_PATH "/tmp/so_g92_requests"
// template do FIFO privado por PID
#define RUNNER_FIFO_TEMPLATE "/tmp/so_g92_runner_%d"
// ficheiro de historico das execucoes finalizadas.
#define HISTORY_LOG_PATH "tmp/history.log"

// limite maximo da fila scheduled e da lista executing.
#define MAX_QUEUE_ITEMS 128

/* ---------- Request types (runner -> controller) ---------- */

typedef enum {
    // pedido de submissao de comando para execucao.
    REQ_EXEC = 1,
    // pedido de consulta do estado atual.
    REQ_QUERY,
    // pedido de encerramento do controller.
    REQ_SHUTDOWN,
    // notificacao de comando concluido.
    REQ_FINISHED
} request_type_t;


typedef struct {
    // tipo de pedido (REQ_EXEC, REQ_QUERY, etc.)
    request_type_t type;
    // PID do runner emissor 
    pid_t runner_pid;
    // ID do utilizador que fez o pedido (obtido via getuid() no runner).
    int user_id;
    // usado em REQ_FINISHED para identificar comando concluído
    long command_id;    
    // codigo final de saida do comando (em REQ_FINISHED), ou 0 noutros casos.
    int exit_status;    
} request_message_t;

/* ---------- Response types (controller -> runner) ---------- */


typedef enum {
    // runner autorizado a executar.
    RESP_ALLOW_EXECUTION = 1,
    // resposta para pedido de consulta.
    RESP_QUERY_RESULT,
    // controller aceitou pedido de shutdown.
    RESP_SHUTDOWN_ACCEPTED,
    // controller terminou definitivamente.
    RESP_CONTROLLER_EXITED,
    // erro funcional/protocolar.
    RESP_ERROR
} response_type_t;

/*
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
*/

typedef struct {
    response_type_t type;
    long command_id;
    char error_message[128];
} simple_response_t;

typedef struct {
    int user_id;
    long command_id;
} command_info_t;

typedef struct {
    response_type_t type;
    int executing_count;
    int scheduled_count;
    command_info_t executing[MAX_QUEUE_ITEMS];
    command_info_t scheduled[MAX_QUEUE_ITEMS];
} query_response_t;

typedef struct {
    char *argv[MAX_CMD_ARGS];
    int argc;
    char *input_file;
    char *output_file;
    char *error_file;
} parsed_command_t;


int run_controller(int max_parallel, const char *sched_policy);
int run_runner(int argc, char *argv[]);

#endif
