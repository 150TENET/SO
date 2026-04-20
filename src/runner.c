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

typedef struct {
    char *argv[MAX_CMD_ARGS];
    int argc;
    char *input_file;
    char *output_file;
    char *error_file;
} parsed_command_t;

static int open_fifo(const char *path, int flags) {
    int fd = open(path, flags);
    if (fd < 0) {
        perror("open fifo");
    }
    return fd;
}

static void build_runner_fifo_path(pid_t pid, char *buffer, size_t buffer_len) {
    snprintf(buffer, buffer_len, RUNNER_FIFO_TEMPLATE, (int)pid);
}

/*
 * Change #4: removed generate_command_id() — the controller assigns IDs.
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

/* Change #5: separate read functions for simple and query responses */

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

/* Change #5: print_query_result now takes query_response_t */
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
 * Changes #1, #4, #5:
 *  - Prints "submitted" immediately after sending (no ACK to wait for)
 *  - No command_id generated locally; receives it from controller in response
 *  - Uses simple_response_t instead of response_message_t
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

/* Change #5: mode_query uses query_response_t */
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

/* Change #5: mode_shutdown uses simple_response_t */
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
