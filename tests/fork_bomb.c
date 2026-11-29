#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void) {
    int spawned = 0;
    for (int i = 0; i < 128; i++) {
        pid_t pid = fork();
        // fork refused, the process limit worked
        if (pid < 0) {
            fprintf(stderr, "fork() blocked after %d children: %s\n",
                    spawned, strerror(errno));
            // reap the kids we did make before leaving
            while (wait(NULL) > 0) {
            }
            return 2;
        }
        // child just sleeps a bit so they all exist at the same time
        if (pid == 0) {
            sleep(2);
            _exit(0);
        }
        spawned++;
    }

    // every fork worked, so the limit was not applied
    while (wait(NULL) > 0) {
    }
    printf("Spawned all %d children without hitting RLIMIT_NPROC\n", spawned);
    return 0;
}