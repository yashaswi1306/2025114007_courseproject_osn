// simplest test job, prints one line and exits 0
#include <stdio.h>
#include <unistd.h>

int main(void) {
    // pid shows that each run is a fresh process
    printf("Hello from Distributed Compute Cluster job (PID %d)!\n", (int)getpid());
    fflush(stdout);
    return 0;
}