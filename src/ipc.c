#include "ipc.h"

int open_fifo(const char *path, int flags) {
    int fd = open(path, flags);
    if (fd < 0) {
        perror("open fifo");
    }
    return fd;
}

void build_runner_fifo_path(pid_t pid, char *buffer, size_t buffer_len) {
    snprintf(buffer, buffer_len, RUNNER_FIFO_TEMPLATE, (int)pid);
}

static int send_message_to_runner(pid_t runner_pid, const void *message, size_t message_size) {
    char fifo_path[4096];
    int fifo_fd;
    ssize_t n;

    build_runner_fifo_path(runner_pid, fifo_path, sizeof(fifo_path));
    fifo_fd = open_fifo(fifo_path, O_WRONLY);
    if (fifo_fd < 0) {
        return -1;
    }

    n = write(fifo_fd, message, message_size);
    close(fifo_fd);

    if (n != (ssize_t)message_size) {
        perror("write runner fifo");
        return -1;
    }
    return 0;
}

int send_request_message(const request_message_t *request) {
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

int send_simple_response_message(pid_t runner_pid, const simple_response_t *response) {
    return send_message_to_runner(runner_pid, response, sizeof(*response));
}

int send_query_response_message(pid_t runner_pid, const query_response_t *response) {
    return send_message_to_runner(runner_pid, response, sizeof(*response));
}