#ifndef IPC_H
#define IPC_H

#include "common.h"

int open_fifo(const char *path, int flags);
void build_runner_fifo_path(pid_t pid, char *buffer, size_t buffer_len);
int send_request_message(const request_message_t *request);
int send_simple_response_message(pid_t runner_pid, const simple_response_t *response);
int send_query_response_message(pid_t runner_pid, const query_response_t *response);

#endif