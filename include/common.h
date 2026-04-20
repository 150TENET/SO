#ifndef COMMON_H
#define COMMON_H

#include <sys/time.h>
#include <limits.h>
#include <sys/types.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define REQUEST_FIFO_PATH "/tmp/so_g92_requests"
#define RUNNER_FIFO_TEMPLATE "/tmp/so_g92_runner_%d"
#define HISTORY_LOG_PATH "tmp/history.log"

#define MAX_QUEUE_ITEMS 128

/* ---------- Request types (runner -> controller) ---------- */

typedef enum {
    REQ_EXEC = 1,
    REQ_QUERY,
    REQ_SHUTDOWN,
    REQ_FINISHED
} request_type_t;

/*
 * Change #2: removed submitted_at — the controller timestamps on receipt.
 * Change #4: removed command_id — the controller assigns it centrally.
 */
typedef struct {
    request_type_t type;
    pid_t runner_pid;
    int user_id;
    long command_id;    /* only used in REQ_FINISHED (controller-assigned) */
    int exit_status;    /* only used in REQ_FINISHED */
} request_message_t;

/* ---------- Response types (controller -> runner) ---------- */

/*
 * Change #1: removed RESP_ACK_SUBMITTED — the runner prints "submitted"
 *            immediately after sending the request, no ACK needed.
 */
typedef enum {
    RESP_ALLOW_EXECUTION = 1,
    RESP_QUERY_RESULT,
    RESP_SHUTDOWN_ACCEPTED,
    RESP_CONTROLLER_EXITED,
    RESP_ERROR
} response_type_t;

/*
 * Change #5: split into two structs.
 * simple_response_t (~140 bytes) for all types except RESP_QUERY_RESULT.
 * query_response_t  (~3 KB) only for RESP_QUERY_RESULT.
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

int run_controller(int max_parallel, const char *sched_policy);
int run_runner(int argc, char *argv[]);

#endif
