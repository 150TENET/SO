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

typedef enum {
    REQ_EXEC = 1,
    REQ_QUERY,
    REQ_SHUTDOWN,
    REQ_FINISHED
} request_type_t;

typedef struct {
    request_type_t type;
    pid_t runner_pid;
    int user_id;
    long command_id;
    int exit_status;
    struct timeval submitted_at;
} request_message_t;

typedef enum {
    RESP_ACK_SUBMITTED = 1,
    RESP_ALLOW_EXECUTION,
    RESP_QUERY_RESULT,
    RESP_SHUTDOWN_ACCEPTED,
    RESP_CONTROLLER_EXITED,
    RESP_ERROR
} response_type_t;

typedef struct {
    int user_id;
    long command_id;
} command_info_t;

typedef struct {
    response_type_t type;
    long command_id;
    int error_code;
    int executing_count;
    int scheduled_count;
    command_info_t executing[MAX_QUEUE_ITEMS];
    command_info_t scheduled[MAX_QUEUE_ITEMS];
    char error_message[128];
} response_message_t;

int run_controller(int max_parallel, const char *sched_policy);
int run_runner(int argc, char *argv[]);

#endif
