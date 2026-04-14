#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int open_fifo(const char *path, int flags) {
	int fd = open(path, flags);
	if (fd < 0) {
		perror("open fifo");
	}
	return fd;
}

static int send_status(int status_fd, status_code_t code, int exit_status) {
	status_message_t status_msg;
	ssize_t n;

	memset(&status_msg, 0, sizeof(status_msg));
	status_msg.runner_pid = getpid();
	status_msg.code = code;
	status_msg.exit_status = exit_status;

	n = write(status_fd, &status_msg, sizeof(status_msg));
	if (n != (ssize_t)sizeof(status_msg)) {
		perror("write status_fifo");
		return -1;
	}
	return 0;
}

static int parse_command(char *command, char *args[MAX_ARGS]) {
	int argc = 0;
	char *token = strtok(command, " \t");

	while (token != NULL && argc < MAX_ARGS - 1) {
		args[argc++] = token;
		token = strtok(NULL, " \t");
	}
	args[argc] = NULL;
	return argc;
}

int run_runner(void) {
	int cmd_fd;
	int status_fd;

	cmd_fd = open_fifo(CMD_FIFO_PATH, O_RDWR);
	if (cmd_fd < 0) {
		return -1;
	}

	status_fd = open_fifo(STATUS_FIFO_PATH, O_RDWR);
	if (status_fd < 0) {
		close(cmd_fd);
		return -1;
	}

	send_status(status_fd, STATUS_STARTED, 0);
	printf("Runner %d pronto e à espera de comandos.\n", getpid());

	while (1) {
		command_message_t cmd_msg;
		ssize_t n = read(cmd_fd, &cmd_msg, sizeof(cmd_msg));

		if (n == 0) {
			continue;
		}
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			perror("read cmd_fifo");
			break;
		}
		if (n != (ssize_t)sizeof(cmd_msg)) {
			fprintf(stderr, "Mensagem de comando incompleta recebida.\n");
			continue;
		}

		if (cmd_msg.type == CMD_TERMINATE) {
			send_status(status_fd, STATUS_TERMINATED, 0);
			break;
		}

		if (cmd_msg.type == CMD_EXECUTE) {
			pid_t child_pid;
			int wait_status;
			int exit_status;
			char command_copy[MAX_COMMAND_LEN];
			char *args[MAX_ARGS];

			if (send_status(status_fd, STATUS_CMD_RECEIVED, 0) != 0) {
				break;
			}

			if (send_status(status_fd, STATUS_EXECUTING, 0) != 0) {
				break;
			}

			memset(command_copy, 0, sizeof(command_copy));
			strncpy(command_copy, cmd_msg.command_string, MAX_COMMAND_LEN - 1);

			if (parse_command(command_copy, args) == 0) {
				send_status(status_fd, STATUS_ERROR, 1);
				continue;
			}

			child_pid = fork();
			if (child_pid < 0) {
				perror("fork");
				send_status(status_fd, STATUS_ERROR, 1);
				continue;
			}

			if (child_pid == 0) {
				execvp(args[0], args);
				perror("execvp");
				_exit(127);
			}

			if (waitpid(child_pid, &wait_status, 0) < 0) {
				perror("waitpid");
				send_status(status_fd, STATUS_ERROR, 1);
				continue;
			}

			if (WIFEXITED(wait_status)) {
				exit_status = WEXITSTATUS(wait_status);
				if (exit_status == 0) {
					send_status(status_fd, STATUS_COMPLETED, exit_status);
				} else {
					send_status(status_fd, STATUS_ERROR, exit_status);
				}
			} else if (WIFSIGNALED(wait_status)) {
				exit_status = 128 + WTERMSIG(wait_status);
				send_status(status_fd, STATUS_ERROR, exit_status);
			} else {
				send_status(status_fd, STATUS_ERROR, 1);
			}
		}
	}

	close(cmd_fd);
	close(status_fd);
	return 0;
}