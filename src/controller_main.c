#include "common.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>


/*
main:

- valida argc == 3
- converte argv[1] para long (max_parallel)
- valida numero positivo
- chama run_controller((int)max_parallel, argv[2])
*/

int main(int argc, char *argv[]) {
    char *endptr;
    long max_parallel;

    if (argc != 3) {
        write(STDERR_FILENO, "Usage: ./controller <parallel-commands> <sched-policy>\n", 56);
        return 1;
    }

    max_parallel = strtol(argv[1], &endptr, 10);
    if (endptr == argv[1] || *endptr != '\0' || max_parallel <= 0) {
        write(STDERR_FILENO, "controller: invalid parallel-commands\n", 38);
        return 1;
    }

    return run_controller((int)max_parallel, argv[2]);
}
