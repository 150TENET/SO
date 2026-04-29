CC = gcc
CFLAGS = -Wall -Wextra -g -Iinclude
LDFLAGS =

all: folders controller runner symlinks

controller: bin/controller
runner: bin/runner

folders:
	@mkdir -p src include obj bin tmp

bin/controller: obj/controller.o obj/controller_main.o obj/ipc.o
	$(CC) $(LDFLAGS) $^ -o $@

bin/runner: obj/runner.o obj/runner_main.o obj/ipc.o obj/parser.o
	$(CC) $(LDFLAGS) $^ -o $@

obj/%.o: src/%.c
	$(CC) $(CFLAGS) -c $< -o $@

symlinks: bin/controller bin/runner
	@ln -sf bin/controller controller
	@ln -sf bin/runner runner

clean:
	rm -f obj/* bin/*
	rm -f controller runner
	rm -rf tmp/*
