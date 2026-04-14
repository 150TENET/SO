#include "common.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int create_fifo_if_needed(const char *fifo_path) {
    if (mkfifo(fifo_path, 0666) == -1 && errno != EEXIST) {
        perror("mkfifo");
        return -1;
    }
    return 0;
}

static int open_fifo(const char *path, int flags) {
    int fd = open(path, flags);
    if (fd < 0) {
        perror("open fifo");
    }
    return fd;
}

static void trim_newline(char *s) {
    size_t len = strlen(s);
    if (len > 0 && s[len - 1] == '\n') {
        s[len - 1] = '\0';
    }
}

static const char *status_to_string(status_code_t code) {
    switch (code) {
    case STATUS_STARTED:
        return "STATUS_STARTED";
    case STATUS_CMD_RECEIVED:
        return "STATUS_CMD_RECEIVED";
    case STATUS_EXECUTING:
        return "STATUS_EXECUTING";
    case STATUS_COMPLETED:
        return "STATUS_COMPLETED";
    case STATUS_ERROR:
        return "STATUS_ERROR";
    case STATUS_TERMINATED:
        return "STATUS_TERMINATED";
    default:
        return "STATUS_UNKNOWN";
    }
}

int run_controller(void) {
    int cmd_fd;
    int status_fd;
    char input[MAX_COMMAND_LEN];

    if (create_fifo_if_needed(CMD_FIFO_PATH) != 0) {
        return -1;
    }
    if (create_fifo_if_needed(STATUS_FIFO_PATH) != 0) {
        return -1;
    }

    cmd_fd = open_fifo(CMD_FIFO_PATH, O_RDWR);
    if (cmd_fd < 0) {
        return -1;
    }

    status_fd = open_fifo(STATUS_FIFO_PATH, O_RDWR);
    if (status_fd < 0) {
        close(cmd_fd);
        return -1;
    }

    printf("Controller pronto. Escreve comandos (ou 'exit' para terminar).\n");

    while (1) {
        command_message_t cmd_msg;
        status_message_t status_msg;
        ssize_t n;

        printf("controller> ");
        fflush(stdout);

        if (fgets(input, sizeof(input), stdin) == NULL) {
            break;
        }

        trim_newline(input);
        if (input[0] == '\0') {
            continue;
        }

        memset(&cmd_msg, 0, sizeof(cmd_msg));
        cmd_msg.type = CMD_EXECUTE;
        cmd_msg.runner_pid = 0;
        strncpy(cmd_msg.command_string, input, MAX_COMMAND_LEN - 1);

        if (strcmp(input, "exit") == 0 || strcmp(input, "quit") == 0) {
            cmd_msg.type = CMD_TERMINATE;
        }

        n = write(cmd_fd, &cmd_msg, sizeof(cmd_msg));
        if (n != (ssize_t)sizeof(cmd_msg)) {
            perror("write cmd_fifo");
            break;
        }

        if (cmd_msg.type == CMD_TERMINATE) {
            break;
        }

        for (int i = 0; i < 16; i++) {
            n = read(status_fd, &status_msg, sizeof(status_msg));
            if (n == (ssize_t)sizeof(status_msg)) {
                printf("[status] runner=%d code=%s exit=%d\n",
                       status_msg.runner_pid,
                       status_to_string(status_msg.code),
                       status_msg.exit_status);
                if (status_msg.code == STATUS_COMPLETED || status_msg.code == STATUS_ERROR) {
                    break;
                }
            } else if (n < 0) {
                perror("read status_fifo");
                break;
            }
        }
    }

    close(cmd_fd);
    close(status_fd);
    unlink(CMD_FIFO_PATH);
    unlink(STATUS_FIFO_PATH);
    return 0;
}