#ifndef COMMON_H
#define COMMON_H

#include <limits.h>
#include <sys/types.h>

#define CMD_FIFO_PATH "/tmp/cmd_fifo"
#define STATUS_FIFO_PATH "/tmp/status_fifo"
#define MAX_COMMAND_LEN 256
#define MAX_ARGS 64

typedef enum {
        CMD_EXECUTE,
        CMD_TERMINATE,
        // Adicionar outros comandos se necessário
    } command_type_t;

    typedef struct {
        command_type_t type;
        pid_t runner_pid; // Opcional, mas pode ser útil se o controller enviar comandos para runners específicos
        char command_string[MAX_COMMAND_LEN]; // Array de tamanho variável para armazenar o comando a ser executado, se necessário
    } command_message_t;

// Mensagem de status enviada dos runners para o controller
// Deve conter o tipo de status e as informações relevantes para o controller, e o PID do runner que está enviando o status
typedef enum {
        STATUS_STARTED,      // Runner iniciou e está pronto para receber comandos
        STATUS_CMD_RECEIVED, // Runner recebeu um comando
        STATUS_EXECUTING,    // Runner está a executar um comando
        STATUS_COMPLETED,    // Runner completou a execução de um comando com sucesso
        STATUS_ERROR,        // Runner encontrou um erro durante a execução
        STATUS_TERMINATED,   // Runner terminou
    } status_code_t;

    typedef struct {
        pid_t runner_pid;
        status_code_t code;
        int exit_status; // Código de saída do comando executado (relevante para STATUS_COMPLETED/STATUS_ERROR)
        // Pode adicionar outros campos conforme necessário, e.g., para reportar stderr
    } status_message_t;

int run_controller(void);
int run_runner(void);

#endif
