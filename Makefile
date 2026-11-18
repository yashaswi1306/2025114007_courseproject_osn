CC = gcc
CFLAGS = -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -O2 -g -Isrc/shared -Isrc/scheduler -Isrc/worker -Isrc/client

# source files for each program, shared ones go into all three
SHARED_SRCS = src/shared/log_utils.c src/shared/net_utils.c src/shared/sha1.c
SCHED_SRCS = src/scheduler/main.c src/scheduler/outbox.c src/scheduler/worker_registry.c src/scheduler/job_manager.c src/scheduler/scheduler_pass.c src/scheduler/client_handler.c src/scheduler/client_queries.c
WORKER_SRCS = src/worker/main.c src/worker/sandbox_exec.c src/worker/monitor_telemetry.c src/worker/cache_ckpt.c
CLIENT_SRCS = src/client/main.c src/client/commands.c

# plain "make" builds everything
all: scheduler worker client test_bins

# each program rebuilds when any of its .c files or headers change
scheduler: $(SHARED_SRCS) $(SCHED_SRCS) src/scheduler/scheduler.h src/shared/net_utils.h src/shared/cluster_protocol.h
	$(CC) $(CFLAGS) -o scheduler $(SHARED_SRCS) $(SCHED_SRCS)

worker: $(SHARED_SRCS) $(WORKER_SRCS) src/worker/worker.h src/shared/net_utils.h src/shared/cluster_protocol.h
	$(CC) $(CFLAGS) -o worker $(SHARED_SRCS) $(WORKER_SRCS)

client: $(SHARED_SRCS) $(CLIENT_SRCS) src/client/client.h src/shared/net_utils.h src/shared/cluster_protocol.h
	$(CC) $(CFLAGS) -o client $(SHARED_SRCS) $(CLIENT_SRCS)

# the test jobs have their own Makefile in tests/
test_bins:
	$(MAKE) -C tests all

# remove everything make built, plus the worker cache folders
clean:
	rm -f ./scheduler ./worker ./client
	rm -rf *.dSYM cache cache_*
	$(MAKE) -C tests clean

# these are command names, not files
.PHONY: all test_bins clean
