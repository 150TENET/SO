/*
 * runner.c - Cliente de execução de comandos
 *
 * O runner é o cliente que:
 * 1. Submete pedidos de execução ao controller
 * 2. Aguarda autorização para executar (para respeitar limite de paralelismo)
 * 3. Executa comandos (com suporte a pipes | e redireções <, >, 2>)
 * 4. Notifica o controller quando a execução termina
 *
 * Comunicação IPC:
 * - FIFO Global: /tmp/so_g92_requests (runner -> controller para enviar pedidos)
 * - FIFO Privado: /tmp/so_g92_runner_<pid> (controller -> runner para enviar respostas)
 *
 * Modos de funcionamento:
 * -e <user-id> <command> [args...]  : submete e executa comando
 * -c                                  : consulta estado de executing/scheduled
 * -s                                  : pede shutdown do controller
 */

#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_PIPE_CMDS 16
#define MAX_CMD_ARGS 64
#define MAX_CMD_LINE 4096

/*
 * Representa um comando individual numa pipeline (potencialmente separado por |).
 * Armazena:
 * - argv: array de argumentos (programa + argumentos)
 * - argc: número de argumentos
 * - input_file/output_file/error_file: ficheiros de redireção (se houver)
 */
typedef struct {
    char *argv[MAX_CMD_ARGS];
    int argc;
    char *input_file;
    char *output_file;
    char *error_file;
} parsed_command_t;

/*
 * open_fifo: wrapper de open com perror
 *
 * Abre um FIFO (ou qualquer ficheiro) com flags especificadas.
 * Se falhar, imprime mensagem de erro com perror() e devolve -1.
 *
 * Argumentos:
 *   path: caminho do FIFO
 *   flags: flags de abertura (O_RDONLY, O_WRONLY, O_RDWR, etc.)
 *
 * Retorna:
 *   > 0: file descriptor aberto com sucesso
 *   -1: erro (errno definido)
 */
static int open_fifo(const char *path, int flags) {
    int fd = open(path, flags);
    if (fd < 0) {
        perror("open fifo");
    }
    return fd;
}

/*
 * build_runner_fifo_path: gera caminho privado do FIFO para este runner
 *
 * Cada runner tem um FIFO privado único identificado pelo seu PID.
 * O controller usa este caminho para enviar respostas individuais.
 *
 * Argumentos:
 *   pid: PID do runner
 *   buffer: where to write path
 *   buffer_len: size of buffer
 *
 * Exemplo: /tmp/so_g92_runner_12345 para PID=12345
 */
static void build_runner_fifo_path(pid_t pid, char *buffer, size_t buffer_len) {
    snprintf(buffer, buffer_len, RUNNER_FIFO_TEMPLATE, (int)pid);
}

/*
 * send_request: envia pedido ao controller via FIFO global
 *
 * Abre FIFO global do controller com O_WRONLY | O_NONBLOCK.
 * A flag O_NONBLOCK evita bloqueio indefinido se controller não estiver a ouvir.
 * Comportamento:
 *   - ENXIO/ENOENT: controller não está ativo (erro específico do utilizador)
 *   - Outros: erro genérico (reportado com perror)
 *
 * Escreve a estrutura request_message_t completa atomicamente (espera-se que caiba em PIPE_BUF).
 * Valida tamanho escrito para detetar truncamentos.
 *
 * Argumentos:
 *   request: apointer para request_message_t preenchido
 *
 * Retorna:
 *   0: sucesso
 *   -1: erro (controller não ativo ou falha de escrita)
 */
static int send_request(const request_message_t *request) {
    int request_fd;
    ssize_t n;

    request_fd = open(REQUEST_FIFO_PATH, O_WRONLY | O_NONBLOCK);
    if (request_fd < 0) {
        if (errno == ENXIO || errno == ENOENT) {
            write(STDERR_FILENO, "runner: controller is not running\n", 33);
        } else {
            perror("open request fifo");
        }
        return -1;
    }

    n = write(request_fd, request, sizeof(*request));
    close(request_fd);

    if (n != (ssize_t)sizeof(*request)) {
        perror("write request fifo");
        return -1;
    }
    return 0;
}

/*
 * create_runner_fifo: cria ou recria FIFO privado para respostas do controller
 *
 * Se FIFO já existir (EEXIST), remove-a e recria.
 * Isto evita lixo residual de execuções anteriores com o mesmo PID reutilizado tardiamente.
 *
 * O FIFO é criado com permissões 0666 para permitir acesso do controller/runner.
 *
 * Argumentos:
 *   path: buffer onde escrever caminho (preenchido por build_runner_fifo_path)
 *   path_len: tamanho do buffer
 *
 * Retorna:
 *   0: sucesso
 *   -1: erro na criação/recriação
 */
static int create_runner_fifo(char *path, size_t path_len) {
    build_runner_fifo_path(getpid(), path, path_len);

    if (mkfifo(path, 0666) == -1) {
        if (errno != EEXIST) {
            perror("mkfifo runner");
            return -1;
        }
        unlink(path);
        if (mkfifo(path, 0666) == -1) {
            perror("mkfifo runner");
            return -1;
        }
    }
    return 0;
}

/*
 * wait_simple_response: lê resposta simples do controller
 *
 * Lê exatamente sizeof(simple_response_t) do FIF privado.
 * Qualquer leitura parcial é tratada como erro (-1), assumindo contrato de escrita atómica.
 *
 * A estrutura simple_response_t contém:
 *   - type: tipo de resposta (RESP_ALLOW_EXECUTION, RESP_ERROR, etc.)
 *   - command_id: identificador do comando (para correlação)
 *   - error_message: mensagem de erro se houver
 *
 * Argumentos:
 *   response: pointer adonde escrever response_t lida
 *   fifo_fd: file descriptor do FIFO privado já aberto
 *
 * Retorna:
 *   0: sucesso, response preenchida
 *   -1: erro (leitura falhou ou truncada)
 */
static int wait_simple_response(simple_response_t *response, int fifo_fd) {
    ssize_t n;

    n = read(fifo_fd, response, sizeof(*response));
    if (n < 0) {
        perror("read runner fifo");
        return -1;
    }
    if (n != (ssize_t)sizeof(*response)) {
        return -1;
    }
    return 0;
}

/*
 * wait_query_response: lê resposta de consulta (maior, com listas) do controller
 *
 * Lê exatamente sizeof(query_response_t) do FIFO privado.
 * Qualquer leitura parcial é tratada como erro.
 *
 * A estrutura query_response_t contém:
 *   - type: sempre RESP_QUERY_RESULT
 *   - executing_count: quantos comandos estão em execução
 *   - scheduled_count: quantos comandos estão em espera
 *   - executing[]: array de command_info_t (user_id, command_id)
 *   - scheduled[]: array de command_info_t
 *
 * Argumentos:
 *   response: pointer adonde escrever query_response_t lida
 *   fifo_fd: file descriptor do FIFO privado já aberto
 *
 * Retorna:
 *   0: sucesso, response preenchida
 *   -1: erro
 */
static int wait_query_response(query_response_t *response, int fifo_fd) {
    ssize_t n;

    n = read(fifo_fd, response, sizeof(*response));
    if (n < 0) {
        perror("read runner fifo");
        return -1;
    }
    if (n != (ssize_t)sizeof(*response)) {
        return -1;
    }
    return 0;
}

/*
 * print_query_result: imprime estado de executing/scheduled de forma legível
 *
 * Formato:
 *   ---
 *   Executing
 *   user-id <id> - command-id <id>
 *   ...
 *   ---
 *   Scheduled
 *   user-id <id> - command-id <id>
 *   ...
 *
 * Usa write() em vez de printf para evitar buffering issues.
 * Cada linha é montada num buffer intermédio antes de escrever.
 *
 * Argumentos:
 *   response: query_response_t já recebida do controller
 */
static void print_query_result(const query_response_t *response) {
    int i;
    char buf[256];
    int len;

    write(STDOUT_FILENO, "---\nExecuting\n", 14);
    for (i = 0; i < response->executing_count; i++) {
        len = snprintf(buf, sizeof(buf),
                       "user-id %d - command-id %ld\n",
                       response->executing[i].user_id,
                       response->executing[i].command_id);
        if (len > 0) write(STDOUT_FILENO, buf, (size_t)len);
    }

    write(STDOUT_FILENO, "---\nScheduled\n", 14);
    for (i = 0; i < response->scheduled_count; i++) {
        len = snprintf(buf, sizeof(buf),
                       "user-id %d - command-id %ld\n",
                       response->scheduled[i].user_id,
                       response->scheduled[i].command_id);
        if (len > 0) write(STDOUT_FILENO, buf, (size_t)len);
    }
}

/*
 * parse_redirection_token: detecta e extrai operador e path de redirecção
 *
 * Reconhece redirecções em dois formatos:
 *   - Separado: "<", ">", "2>" seguido de path no token seguinte
 *   - Inline: "<path", ">path", "2>path" (path junta ao operador)
 *
 * Retorna:
 *   1: é um operador de redirecção (op e path_inline preenchidos)
 *   0: não é operador (parse depois de outro token na sequência de argumentos)
 *
 * Argumentos:
 *   token: token atual a analisar
 *   op: [OUT] pointer para string do operador ("<", ">", "2>")
 *   path_inline: [OUT] pointer para path já no token (NULL se separado)
 *
 * Exemplo:
 *   parse_redirection_token("<", &op, &path_inline)      -> op="<", path_inline=NULL
 *   parse_redirection_token(">/tmp/out", &op, &path_inline) -> op=">", path_inline="/tmp/out"
 */
static int parse_redirection_token(const char *token, const char **op, const char **path_inline) {
    if (strcmp(token, "<") == 0 || strcmp(token, ">") == 0 || strcmp(token, "2>") == 0) {
        *op = token;
        *path_inline = NULL;
        return 1;
    }

    if (strncmp(token, "2>", 2) == 0 && token[2] != '\0') {
        *op = "2>";
        *path_inline = token + 2;
        return 1;
    }

    if (token[0] == '>' && token[1] != '\0') {
        *op = ">";
        *path_inline = token + 1;
        return 1;
    }

    if (token[0] == '<' && token[1] != '\0') {
        *op = "<";
        *path_inline = token + 1;
        return 1;
    }

    return 0;
}

/*
 * parse_command_tokens: divide linha em comandos (separados por |) e redirecções
 *
 * Processa lista de tokens cmd_argv e constrói array de parsed_command_t.
 * Cada comando é separado por token "|".
 * Dentro de cada comando, redirecções (<, >, 2>) são capturadas.
 *
 * Regras:
 *   - Pipe sem comando antes/depois gera erro (-1)
 *   - Múltiplas redirecções do mesmo tipo sobrescrevem-se (última vence)
 *   - Valida limites: <=MAX_PIPE_CMDS pipe stages, <=MAX_CMD_ARGS args por comando
 *
 * Argumentos:
 *   cmd_argc: número de tokens
 *   cmd_argv: array de tokens
 *   commands: [OUT] array de parsed_command_t preenchido
 *   num_commands: [OUT] número de comandos parseados
 *
 * Retorna:
 *   0: sucesso, num_commands preenchido
 *   -1: erro (pipe vazio, limite excedido, etc.)
 *
 * Exemplo:
 *   Input: ["echo", "hello", ">", "out.txt"]
 *   Output: 1 comando, commands[0].argv=["echo", "hello", NULL], commands[0].output_file="out.txt"
 */
static int parse_command_tokens(int cmd_argc, char **cmd_argv, parsed_command_t commands[], int *num_commands) {
    int i;
    int cmd_idx = 0;

    memset(commands, 0, sizeof(parsed_command_t) * MAX_PIPE_CMDS);

    for (i = 0; i < cmd_argc; i++) {
        const char *op;
        const char *path_inline;
        char *token = cmd_argv[i];

        if (strcmp(token, "|") == 0) {
            if (commands[cmd_idx].argc == 0) {
                return -1;
            }
            commands[cmd_idx].argv[commands[cmd_idx].argc] = NULL;
            cmd_idx++;
            if (cmd_idx >= MAX_PIPE_CMDS) {
                return -1;
            }
            continue;
        }

        if (parse_redirection_token(token, &op, &path_inline)) {
            char *path = NULL;

            if (path_inline != NULL) {
                path = (char *)path_inline;
            } else {
                if (i + 1 >= cmd_argc) {
                    return -1;
                }
                i++;
                path = cmd_argv[i];
            }

            if (strcmp(op, "<") == 0) {
                commands[cmd_idx].input_file = path;
            } else if (strcmp(op, ">") == 0) {
                commands[cmd_idx].output_file = path;
            } else {
                commands[cmd_idx].error_file = path;
            }

            continue;
        }

        if (commands[cmd_idx].argc >= MAX_CMD_ARGS - 1) {
            return -1;
        }

        commands[cmd_idx].argv[commands[cmd_idx].argc++] = token;
    }

    if (commands[cmd_idx].argc == 0) {
        return -1;
    }

    commands[cmd_idx].argv[commands[cmd_idx].argc] = NULL;
    *num_commands = cmd_idx + 1;
    return 0;
}

/*
 * apply_redirections: aplica stdin/stdout/stderr redirections a um comando
 *
 * Para cada redirecção definida (input_file, output_file, error_file):
 *   1. Abre ficheiro com flags apropriadas
 *   2. Redireciona via dup2 para std*_FILENO
 *   3. Fecha fd temporário
 *
 * Semantica:
 *   - input_file (<): abre com O_RDONLY
 *   - output_file (>): abre com O_WRONLY | O_CREAT | O_TRUNC (trunca se existir)
 *   - error_file (2>): abre com O_WRONLY | O_CREAT | O_TRUNC
 *
 * Normalmente chamado no processo filho após fork() mas antes de execvp().
 * Se falhar, retorna -1 (filho efetua _exit(127) após esta chamada).
 *
 * Argumentos:
 *   cmd: comando parseado com paths de redirecção
 *
 * Retorna:
 *   0: sucesso, todas as redirecções aplicadas
 *   -1: erro ao abrir/dup2
 */
static int apply_redirections(const parsed_command_t *cmd) {
    int fd;

    if (cmd->input_file != NULL) {
        fd = open(cmd->input_file, O_RDONLY);
        if (fd < 0) {
            perror("open input redirect");
            return -1;
        }
        if (dup2(fd, STDIN_FILENO) < 0) {
            perror("dup2 input redirect");
            close(fd);
            return -1;
        }
        close(fd);
    }

    if (cmd->output_file != NULL) {
        fd = open(cmd->output_file, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            perror("open output redirect");
            return -1;
        }
        if (dup2(fd, STDOUT_FILENO) < 0) {
            perror("dup2 output redirect");
            close(fd);
            return -1;
        }
        close(fd);
    }

    if (cmd->error_file != NULL) {
        fd = open(cmd->error_file, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            perror("open stderr redirect");
            return -1;
        }
        if (dup2(fd, STDERR_FILENO) < 0) {
            perror("dup2 stderr redirect");
            close(fd);
            return -1;
        }
        close(fd);
    }

    return 0;
}

/*
 * run_pipeline: executa pipeline (potencialmente multi-stage com pipes)
 *
 * Processa:
 *   1. Parse de tokens em array de parsed_command_t (separação por |, redirecções)
 *   2. Para cada comando i:
 *      - Cria pipe se não for último (para stdout do comando)
 *      - fork()
 *      - Filho:
 *        * Liga stdin ao pipe anterior (se existir)
 *        * Liga stdout ao pipe seguinte (se existir)
 *        * Aplica redirecções do próprio comando
 *        * execvp()
 *      - Pai:
 *        * Fecha descritores não usados
 *   3. Espera todos os filhos com waitpid
 *   4. Devolve status do último comando
 *
 * Semântica importante:
 *   - O status final devolvido corresponde ao último estágio do pipeline
 *   - Isto é coerente com comportamento habitual de shells (sem pipefail)
 *   - Se pipeline falhar em stage intermédio, apenas o último status é reportado
 *
 * Erros possíveis:
 *   - Ficheiro inexistente em redirecção (<)
 *   - Permissões insuficientes
 *   - Falhas de dup2/fork/pipe
 *
 * Argumentos:
 *   cmd_argc: número de tokens na linha
 *   cmd_argv: array de tokens (pode incluir |, <, >, 2>)
 *
 * Retorna:
 *   >= 0: exit status do último comando
 *   -1: erro fatal (parse inválido)
 */
static int run_pipeline(int cmd_argc, char **cmd_argv) {
    parsed_command_t commands[MAX_PIPE_CMDS];
    pid_t pids[MAX_PIPE_CMDS];
    int num_commands;
    int prev_read_fd = -1;
    int i;
    int wait_status;
    int final_status = 1;

    if (parse_command_tokens(cmd_argc, cmd_argv, commands, &num_commands) != 0) {
        write(STDERR_FILENO, "runner: invalid command syntax\n", 31);
        return -1;
    }

    for (i = 0; i < num_commands; i++) {
        int pipefd[2] = { -1, -1 };

        if (i < num_commands - 1) {
            if (pipe(pipefd) < 0) {
                perror("pipe");
                if (prev_read_fd >= 0) {
                    close(prev_read_fd);
                }
                return -1;
            }
        }

        pids[i] = fork();
        if (pids[i] < 0) {
            perror("fork");
            if (pipefd[0] >= 0) {
                close(pipefd[0]);
            }
            if (pipefd[1] >= 0) {
                close(pipefd[1]);
            }
            if (prev_read_fd >= 0) {
                close(prev_read_fd);
            }
            return -1;
        }

        if (pids[i] == 0) {
            if (prev_read_fd >= 0) {
                if (dup2(prev_read_fd, STDIN_FILENO) < 0) {
                    perror("dup2 prev pipe");
                    _exit(127);
                }
            }

            if (i < num_commands - 1) {
                if (dup2(pipefd[1], STDOUT_FILENO) < 0) {
                    perror("dup2 next pipe");
                    _exit(127);
                }
            }

            if (prev_read_fd >= 0) {
                close(prev_read_fd);
            }
            if (pipefd[0] >= 0) {
                close(pipefd[0]);
            }
            if (pipefd[1] >= 0) {
                close(pipefd[1]);
            }

            if (apply_redirections(&commands[i]) != 0) {
                _exit(127);
            }

            execvp(commands[i].argv[0], commands[i].argv);
            perror("execvp");
            _exit(127);
        }

        if (prev_read_fd >= 0) {
            close(prev_read_fd);
        }
        if (pipefd[1] >= 0) {
            close(pipefd[1]);
        }

        prev_read_fd = pipefd[0];
    }

    if (prev_read_fd >= 0) {
        close(prev_read_fd);
    }

    for (i = 0; i < num_commands; i++) {
        if (waitpid(pids[i], &wait_status, 0) < 0) {
            perror("waitpid");
            return -1;
        }

        if (i == num_commands - 1) {
            if (WIFEXITED(wait_status)) {
                final_status = WEXITSTATUS(wait_status);
            } else if (WIFSIGNALED(wait_status)) {
                final_status = 128 + WTERMSIG(wait_status);
            } else {
                final_status = 1;
            }
        }
    }

    return final_status;
}

/*
 * run_command_and_notify: executa pipeline e notifica controller do término
 *
 * Procedimento:
 *   1. Imprime mensagem de início
 *   2. Conta argc dos tokens fornecidos
 *   3. Executa pipeline via run_pipeline()
 *   4. Normaliza erro negativo para exit_status=1
 *   5. Envia REQ_FINISHED ao controller com user_id, command_id e exit_status
 *   6. Imprime mensagem de fim (ou erro se send_request() falhar)
 *
 * Se não conseguir enviar REQ_FINISHED, devolve -1 para indicar falha de comunicação.
 * Caso contrário, devolve o exit_status original do comando.
 *
 * Argumentos:
 *   user_id: identificador unívoco do utilizador
 *   command_id: ID atribuído pelo controller (recebido em RESP_ALLOW_EXECUTION)
 *   cmd_argv: array de argumentos/tokens (já parseados em modo_execute)
 *
 * Retorna:
 *   >= 0: exit_status do comando
 *   -1: erro ao notificar controller
 */
static int run_command_and_notify(int user_id, long command_id, char **cmd_argv) {
    int cmd_argc;
    int exit_status;
    request_message_t finished;

    {
        char msg_buf[128];
        int msg_len = snprintf(msg_buf, sizeof(msg_buf), "[runner] executing command %ld...\n", command_id);
        if (msg_len > 0) write(STDOUT_FILENO, msg_buf, (size_t)msg_len);
    }

    for (cmd_argc = 0; cmd_argv[cmd_argc] != NULL; cmd_argc++) {
    }

    exit_status = run_pipeline(cmd_argc, cmd_argv);
    if (exit_status < 0) {
        exit_status = 1;
    }

    memset(&finished, 0, sizeof(finished));
    finished.type = REQ_FINISHED;
    finished.runner_pid = getpid();
    finished.user_id = user_id;
    finished.command_id = command_id;
    finished.exit_status = exit_status;

    if (send_request(&finished) != 0) {
        return -1;
    }

    {
        char msg_buf[128];
        int msg_len = snprintf(msg_buf, sizeof(msg_buf), "[runner] command %ld finished\n", command_id);
        if (msg_len > 0) write(STDOUT_FILENO, msg_buf, (size_t)msg_len);
    }
    return exit_status;
}

/*
 * mode_execute: submete e executa comando (modo -e)
 *
 * Fluxo:
 *   1. Valida comando não vazio
 *   2. Cria FIFO privado do runner
 *   3. Abre FIFO privado com O_RDWR para receber respostas do controller
 *      (O_RDWR evita EOF se controller não tiver aberto como leitor)
 *   4. Monta REQ_EXEC com user_id (sem command_id, será atribuído pelo controller)
 *   5. Envia para controller via send_request()
 *   6. Entra em loop de espera por simple_response_t:
 *      - RESP_ALLOW_EXECUTION:
 *        * Extrai command_id oficial emitido pelo controller
 *        * Imprime "submitted"
 *        * Executa comando via run_command_and_notify()
 *        * Fecha/remove FIFO
 *        * Retorna status do comando
 *      - RESP_ERROR:
 *        * Imprime mensagem de erro vinda do controller
 *        * Fecha/remove FIFO
 *        * Retorna -1
 *      - Outros:
 *        * Ignora (não deveria receber outros tipos aqui)
 *
 * Observação crítica:
 *   O runner só executa o comando APÓS autorizacao explícita do RESP_ALLOW_EXECUTION.
 *   Isto implementa o controlo central de paralelismo no controller.
 *   Se controller estiver cheio ou bloqueado, runner fica à espera neste ponto.
 *
 * Argumentos:
 *   user_id: identificador do utilizador (recebido de CLI em -e <user-id>)
 *   cmd_argc: número de tokens no comando
 *   cmd_argv: array de tokens do comando
 *
 * Retorna:
 *   >= 0: exit_status do comando executado
 *   -1: erro (comando vazio, criação de FIFO, erro do controller, etc.)
 */
static int mode_execute(int user_id, int cmd_argc, char **cmd_argv) {
    char runner_fifo_path[PATH_MAX];
    int runner_fd;
    request_message_t request;
    simple_response_t response;
    long command_id;
    int result;

    if (cmd_argc <= 0 || cmd_argv == NULL || cmd_argv[0] == NULL) {
        write(STDERR_FILENO, "runner: missing command\n", 24);
        return -1;
    }

    if (create_runner_fifo(runner_fifo_path, sizeof(runner_fifo_path)) != 0) {
        return -1;
    }

    /* Change #6: O_RDWR keeps the FIFO open even when no writers are
     * connected, preventing read() from returning EOF (0). */
    runner_fd = open_fifo(runner_fifo_path, O_RDWR);
    if (runner_fd < 0) {
        unlink(runner_fifo_path);
        return -1;
    }

    memset(&request, 0, sizeof(request));
    request.type = REQ_EXEC;
    request.runner_pid = getpid();
    request.user_id = user_id;
    /* Change #4: no command_id set — controller assigns it */

    if (send_request(&request) != 0) {
        close(runner_fd);
        unlink(runner_fifo_path);
        return -1;
    }

    /*
     * Change #1: loop only handles RESP_ALLOW_EXECUTION and RESP_ERROR.
     * Change #4: command_id comes from the controller response.
     */
    while (1) {
        if (wait_simple_response(&response, runner_fd) != 0) {
            close(runner_fd);
            unlink(runner_fifo_path);
            return -1;
        }

        if (response.type == RESP_ALLOW_EXECUTION) {
            command_id = response.command_id;
            {
                char msg_buf[128];
                int msg_len = snprintf(msg_buf, sizeof(msg_buf),
                                       "[runner] command %ld submitted\n", command_id);
                if (msg_len > 0) write(STDOUT_FILENO, msg_buf, (size_t)msg_len);
            }
            result = run_command_and_notify(user_id, command_id, cmd_argv);
            close(runner_fd);
            unlink(runner_fifo_path);
            return result;
        }

        if (response.type == RESP_ERROR) {
            {
                char err_buf[256];
                int err_len = snprintf(err_buf, sizeof(err_buf),
                                       "[runner] controller error: %s\n",
                                       response.error_message);
                if (err_len > 0) write(STDERR_FILENO, err_buf, (size_t)err_len);
            }
            close(runner_fd);
            unlink(runner_fifo_path);
            return -1;
        }
    }
}

/*
 * mode_query: consulta estado actual do controller (modo -c)
 *
 * Fluxo:
 *   1. Cria FIFO privado do runner
 *   2. Abre FIFO privado com O_RDWR
 *   3. Envia REQ_QUERY ao controller
 *   4. Aguarda query_response_t (estrutura grande com listas)
 *   5. Se tipo correto (RESP_QUERY_RESULT), imprime executing/scheduled
 *   6. Fecha/remove FIFO
 *
 * Retorna:
 *   0: sucesso (consulta respondida normalmente)
 *   -1: erro
 */
static int mode_query(void) {
    char runner_fifo_path[PATH_MAX];
    int runner_fd;
    request_message_t request;
    query_response_t response;

    if (create_runner_fifo(runner_fifo_path, sizeof(runner_fifo_path)) != 0) {
        return -1;
    }

    /* Change #6: O_RDWR keeps the FIFO open even when no writers are
     * connected, preventing read() from returning EOF (0). */
    runner_fd = open_fifo(runner_fifo_path, O_RDWR);
    if (runner_fd < 0) {
        unlink(runner_fifo_path);
        return -1;
    }

    memset(&request, 0, sizeof(request));
    request.type = REQ_QUERY;
    request.runner_pid = getpid();

    if (send_request(&request) != 0) {
        close(runner_fd);
        unlink(runner_fifo_path);
        return -1;
    }

    if (wait_query_response(&response, runner_fd) != 0) {
        close(runner_fd);
        unlink(runner_fifo_path);
        return -1;
    }

    if (response.type == RESP_QUERY_RESULT) {
        print_query_result(&response);
    }

    close(runner_fd);
    unlink(runner_fifo_path);
    return 0;
}

/*
 * mode_shutdown: solicita shutdown graciaco do controller (modo -s)
 *
 * Fluxo:
 *   1. Cria FIFO privado do runner
 *   2. Abre FIFO privado com O_RDWR
 *   3. Envia REQ_SHUTDOWN ao controller
 *   4. Imprime mensagem de progresso
 *   5. Loop até receber RESP_CONTROLLER_EXITED:
 *      - Aguarda simple_response_t
 *      - Se outra resposta, continua loop
 *      - Se RESP_CONTROLLER_EXITED, break
 *   6. Fecha/remove FIFO
 *
 * Semântica importante:
 *   - O pedido de shutdown é aceite cedo pelo controller (RESP_SHUTDOWN_ACCEPTED)
 *   - Mas terminação REAL só ocorre quando nenhum comando ativo nem enfileirado
 *   - Controller drena fila e executa comandos pendentes antes de sair
 *   - Quando fila esvaziada, envia RESP_CONTROLLER_EXITED
 *
 * Retorna:
 *   0: sucesso
 *   -1: erro
 */
static int mode_shutdown(void) {
    char runner_fifo_path[PATH_MAX];
    int runner_fd;
    request_message_t request;
    simple_response_t response;

    if (create_runner_fifo(runner_fifo_path, sizeof(runner_fifo_path)) != 0) {
        return -1;
    }

    /* Change #6: O_RDWR keeps the FIFO open even when no writers are
     * connected, preventing read() from returning EOF (0). */
    runner_fd = open_fifo(runner_fifo_path, O_RDWR);
    if (runner_fd < 0) {
        unlink(runner_fifo_path);
        return -1;
    }

    memset(&request, 0, sizeof(request));
    request.type = REQ_SHUTDOWN;
    request.runner_pid = getpid();

    if (send_request(&request) != 0) {
        close(runner_fd);
        unlink(runner_fifo_path);
        return -1;
    }

    write(STDOUT_FILENO, "[runner] sent shutdown notification\n", 36);
    write(STDOUT_FILENO, "[runner] waiting for controller to shutdown...\n", 47);

    while (1) {
        if (wait_simple_response(&response, runner_fd) != 0) {
            close(runner_fd);
            unlink(runner_fifo_path);
            return -1;
        }

        if (response.type == RESP_CONTROLLER_EXITED) {
            write(STDOUT_FILENO, "[runner] controller exited.\n", 28);
            break;
        }
    }

    close(runner_fd);
    unlink(runner_fifo_path);
    return 0;
}

/*
 * parse_user_id: valida e converte string user-id para inteiro
 *
 * Usa strtol com validação completa:
 *   - Verifica errno (overflow)
 *   - Garante que toda a string foi consumida (endptr == end)
 *   - Valida range [0, INT_MAX]
 *
 * Argumentos:
 *   value: string a converter
 *   user_id: [OUT] inteiro convertido
 *
 * Retorna:
 *   0: sucesso
 *   -1: erro (not a number, overflow, etc.)
 */
static int parse_user_id(const char *value, int *user_id) {
    char *endptr;
    long parsed;

    errno = 0;
    parsed = strtol(value, &endptr, 10);
    if (errno != 0 || endptr == value || *endptr != '\0') {
        return -1;
    }
    if (parsed < 0 || parsed > INT_MAX) {
        return -1;
    }

    *user_id = (int)parsed;
    return 0;
}

/*
 * tokenize_command_args: une argv em string única e retokeniza por whitespace
 *
 * Procedimento:
 *   1. Junta todos argv[i] em string única, separados por espaço
 *   2. Validação de tamanho total (MAX_CMD_LINE)
 *   3. Chamada strtok para dividir por espaço/tab
 *   4. Devolve array de tokens e contagem
 *
 * Limitação conhecida:
 *   - Não suporta quoting avançado (aspas escapadas, backslash semântico de shell, etc.)
 *   - Tokenização é simples: apenas split por whitespace
 *   - Para shell completo, usar sistema externo
 *
 * Argumentos:
 *   cmd_argc: número de argumentos em cmd_argv
 *   cmd_argv: argumentos a juntar
 *   cmd_buf: buffer temporário onde escrever string única
 *   buf_len: tamanho de cmd_buf
 *   tokens: [OUT] array de pointers para tokens
 *   max_tokens: tamanho de tokens array
 *
 * Retorna:
 *   > 0: número de tokens
 *   -1: erro (comando muito longo)
 */
static int tokenize_command_args(int cmd_argc, char **cmd_argv,
                                  char *cmd_buf, size_t buf_len,
                                  char **tokens, int max_tokens) {
    size_t pos = 0;
    int i;
    char *tok;
    int count = 0;

    /* Join all command arguments into a single string */
    for (i = 0; i < cmd_argc; i++) {
        size_t len = strlen(cmd_argv[i]);
        if (pos + len + (i > 0 ? 1 : 0) >= buf_len - 1) {
            write(STDERR_FILENO, "runner: command too long\n", 25);
            return -1;
        }
        if (i > 0) cmd_buf[pos++] = ' ';
        memcpy(cmd_buf + pos, cmd_argv[i], len);
        pos += len;
    }
    cmd_buf[pos] = '\0';

    /* Tokenize by whitespace */
    tok = strtok(cmd_buf, " \t");
    while (tok != NULL && count < max_tokens - 1) {
        tokens[count++] = tok;
        tok = strtok(NULL, " \t");
    }
    tokens[count] = NULL;
    return count;
}

/*
 * run_runner: dispatcher principal do runner
 *
 * Parseia argumentos de CLI e delega para modo apropriado:
 *   -e <user-id> <command> [args...]: Submete e executa comando
 *   -c                               : Consulta estado (executing/scheduled)
 *   -s                               : Pede shutdown do controller
 *
 * Validações:
 *   - Modo -e: valida user_id numérico
 *   - Modo -e: tokeniza comando via tokenize_command_args
 *
 * Argumentos:
 *   argc, argv: line arguments
 *
 * Retorna:
 *   0: sucesso
 *   1: erro de utilização ou falha interna
 */
int run_runner(int argc, char *argv[]) {
    int user_id;

    if (argc < 2) {
        write(STDERR_FILENO,
              "Usage: ./runner -e <user-id> \"<command>\" | -c | -s\n",
              52);
        return 1;
    }

    if (strcmp(argv[1], "-e") == 0) {
        char cmd_buf[MAX_CMD_LINE];
        char *tokens[MAX_CMD_ARGS];
        int token_count;

        if (argc < 4) {
            write(STDERR_FILENO,
                  "Usage: ./runner -e <user-id> \"<command>\" [args...]\n",
                52);
            return 1;
        }

        if (parse_user_id(argv[2], &user_id) != 0) {
            write(STDERR_FILENO, "runner: invalid user-id\n", 24);
            return 1;
        }

        token_count = tokenize_command_args(argc - 3, &argv[3],
                                            cmd_buf, sizeof(cmd_buf),
                                            tokens, MAX_CMD_ARGS);
        if (token_count <= 0) {
            write(STDERR_FILENO, "runner: empty command\n", 22);
            return 1;
        }

        return mode_execute(user_id, token_count, tokens);
    }

    if (strcmp(argv[1], "-c") == 0) {
        return mode_query();
    }

    if (strcmp(argv[1], "-s") == 0) {
        return mode_shutdown();
    }

    write(STDERR_FILENO,
          "Usage: ./runner -e <user-id> \"<command>\" | -c | -s\n",
            52);
    return 1;
}

/*
 * ============================================================================
 * FLUXOS COMPLETOS DE VIDA
 * ============================================================================
 *
 * FLUXO 1: Modo -e (Submissão e execução)
 * ----------------------------------------
 * 1. runner cria FIFO privado (/tmp/so_g92_runner_<pid>)
 * 2. runner envia REQ_EXEC para controller via global FIFO
 *    - message contém: type=REQ_EXEC, runner_pid, user_id
 *    - command_id NÃO é definido (será gerado pelo controller)
 * 3. controller recebe REQ_EXEC:
 *    - gera command_id único e monotónico
 *    - atribui timestamp de rececao
 *    - enfileira em scheduled[] se houver espaço
 *    - devolve erro se fila cheia
 * 4. controller scheduler função:
 *    - verifica se há espaço em executing (< max_parallel)
 *    - escolhe próximo job de scheduled[]
 *      * FIFO: sempre index 0
 *      * FAIR: seleciona user com menos despachos (fairness)
 *    - move para executing
 *    - envia RESP_ALLOW_EXECUTION(command_id) ao runner correto
 * 5. runner recebe RESP_ALLOW_EXECUTION:
 *    - extrai command_id oficial
 *    - imprime "submitted"
 *    - executa pipeline (run_pipeline)
 *      * parsing de tokens: divide por |, extrai < > 2>
 *      * cria pipes entre estágios
 *      * fork cada estágio
 *      * aplica redirecções dup2
 *      * execvp executa cada comando
 *      * pai espera todos com waitpid, devolve status do último
 * 6. runner envia REQ_FINISHED ao controller:
 *    - inclui command_id (para correlação), exit_status, runner_pid
 * 7. controller recebe REQ_FINISHED:
 *    - procura comando em executing[]
 *    - calcula duração (current_time - submitted_at)
 *    - escreve log em tmp/history.log
 *    - remove de executing
 *    - chama schedule_dispatch para autorizar próximo job da fila
 *
 * FLUXO 2: Modo -c (Consulta)
 * ---------------------------
 * 1. runner envia REQ_QUERY para controller
 * 2. controller recebe REQ_QUERY:
 *    - tira snapshot de executing[] e scheduled[]
 *    - constrói query_response_t com lists de command_info_t
 * 3. controller envia query_response_t (grande, até 3KB)
 * 4. runner recebe e imprime:
 *    --- Executing
 *    user-id <id> - command-id <id>
 *    ...
 *    --- Scheduled
 *    user-id <id> - command-id <id>
 *    ...
 *
 * FLUXO 3: Modo -s (Shutdown)
 * ---------------------------
 * 1. runner envia REQ_SHUTDOWN para controller
 * 2. controller recebe REQ_SHUTDOWN:
 *    - marca shutdown_requested = 1
 *    - envia RESP_SHUTDOWN_ACCEPTED
 *    - para de aceitar novos REQ_EXEC (futuros rejeitados com erro)
 * 3. controller scheduler:
 *    - continua despachando jobs de scheduled[] enquanto houver
 *    - quando scheduled[] fica vazia, aguarda executing[] esvaziar
 * 4. controller event loop verifica exit condition:
 *    - if (shutdown_requested && executing_count == 0 && scheduled_count == 0)
 *       { envia RESP_CONTROLLER_EXITED a todos os runners pending }
 * 5. runner recebe RESP_CONTROLLER_EXITED:
 *    - termina
 *
 *
 * DECISÕES DE DESIGN IMPORTANTES
 * ==============================
 *
 * 1. Command ID Assignment
 *    - Centralizado no controller
 *    - Garante unicidade global e ordem de chegada observável
 *    - Alternativa (runner assign): problema com PIDs reutilizados, falta de ordem
 *
 * 2. Timing Measurement
 *    - Controller marca "submitted_at" na rececao (não no runner)
 *    - Rácio: clock do controller é origem de verdade
 *    - Alternativa: runner envia timestamp -> problema com clock skew
 *
 * 3. Response Protocol Split (simple vs query)
 *    - Respostas simples (~140B) para exec/shutdown/error
 *    - Respostas grandes (~3KB) apenas para query
 *    - Rácio: otimiza uso de FIFO, reduz latência para ops normais
 *
 * 4. O_RDWR on runner FIFO
 *    - open(..., O_RDWR) previne EOF quando controller escreve e fecha
 *    - Alternativa (O_RDONLY): read() retorna 0 em EOF, precisa reabertura
 *    - Semântica: runner fica aberto como escritor "fictício" para evitar EOF
 *
 * 5. Fairness Algorithm
 *    - Per-user dispatch count (histograma)
 *    - Seleciona user com menor count (tie-break por FIFO)
 *    - Rácio: simples O(n) em MAX_USERS, evita starvation
 *    - NÃO é round-robin estrito (que exigiria estado por-user de "última posição")
 *
 * 6. Pipeline Execution
 *    - Direct fork/pipe/execvp (sem shell)
 *    - Vantages: controlo, segurança, velocidade
 *    - Limitações: parsing básico (sem quoting de shell)
 *    - Status devolvido: apenas do último pipe stage (coerente com shells)
 */

