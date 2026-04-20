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

/* Change #3: dispatch counter per user for real round-robin */
#define MAX_USERS 256

typedef struct {
    pid_t runner_pid;
    int user_id;
    long command_id;
    struct timeval submitted_at;
} scheduled_command_t;

typedef enum {
    SCHED_FIFO = 0,
    SCHED_FAIR = 1
} sched_policy_t;

/* Change #3: per-user dispatch counter for fair round-robin */
typedef struct {
    int user_id;
    int dispatch_count;
} user_dispatch_t;

typedef struct {
    int max_parallel;
    int shutdown_requested;
    pid_t shutdown_runner_pid;
    sched_policy_t policy;
    int last_dispatched_user;
    scheduled_command_t scheduled[MAX_QUEUE_ITEMS];
    int scheduled_count;
    scheduled_command_t executing[MAX_QUEUE_ITEMS];
    int executing_count;
    /* Change #3: dispatch history for fair scheduling */
    user_dispatch_t user_dispatches[MAX_USERS];
    int user_dispatch_count;
} controller_state_t;

/* Change #4: centralized command ID generator */
static long next_id = 1;

static long generate_command_id(void) {
    return next_id++;
}

static int ensure_runtime_dirs(void) {
    if (mkdir("tmp", 0777) == -1 && errno != EEXIST) {
        perror("mkdir tmp");
        return -1;
    }
    return 0;
}

static int create_fifo_if_needed(const char *path) {
    if (mkfifo(path, 0666) == -1 && errno != EEXIST) {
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

static void build_runner_fifo_path(pid_t pid, char *buffer, size_t buffer_len) {
    snprintf(buffer, buffer_len, RUNNER_FIFO_TEMPLATE, (int)pid);
}

static double elapsed_seconds(const struct timeval *start, const struct timeval *end) {
    double seconds = (double)(end->tv_sec - start->tv_sec);
    double useconds = (double)(end->tv_usec - start->tv_usec) / 1000000.0;
    return seconds + useconds;
}

/* Change #5: separate send functions for simple and query responses */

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

static int append_executing(controller_state_t *state, const scheduled_command_t *command) {
    if (state->executing_count >= MAX_QUEUE_ITEMS) {
        return -1;
    }
    state->executing[state->executing_count++] = *command;
    return 0;
}

/*
 * Change #3: find or create dispatch counter for a user.
 * Returns the number of times this user has been dispatched.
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

/*
 * Change #3: real round-robin — picks the user with the fewest total
 * dispatches that has a pending command. On tie, uses FIFO order.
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

static int find_executing_index(const controller_state_t *state, pid_t runner_pid, long command_id) {
    int i;

    for (i = 0; i < state->executing_count; i++) {
        if (state->executing[i].runner_pid == runner_pid && state->executing[i].command_id == command_id) {
            return i;
        }
    }
    return -1;
}

static void remove_executing_at(controller_state_t *state, int index) {
    int i;

    for (i = index; i < state->executing_count - 1; i++) {
        state->executing[i] = state->executing[i + 1];
    }
    state->executing_count--;
}

/* Change #5: send_query_result now uses query_response_t */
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

/* Change #5: send_simple_response now uses simple_response_t */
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

/*
 * Changes #1, #2, #4:
 *  - No RESP_ACK_SUBMITTED sent (removed from protocol)
 *  - submitted_at timestamped here, not from request
 *  - command_id assigned here via generate_command_id()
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

static int controller_can_exit(const controller_state_t *state) {
    if (!state->shutdown_requested) {
        return 0;
    }
    return state->scheduled_count == 0 && state->executing_count == 0;
}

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
