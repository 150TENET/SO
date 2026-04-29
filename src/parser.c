#include "include/common.h"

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
