#include "common.h"

#include <stdio.h>
#include <string.h>

int main(int argc, char *argv[]) {
	if (argc != 2) {
		fprintf(stderr, "Uso: %s [controller|runner]\n", argv[0]);
		return 1;
	}

	if (strcmp(argv[1], "controller") == 0) {
		return run_controller();
	}
	if (strcmp(argv[1], "runner") == 0) {
		return run_runner();
	}

	fprintf(stderr, "Modo inválido: %s\n", argv[1]);
	return 1;
}
