#include <signal.h>
#include <stdio.h>

int main(void) {
    printf("About to trigger SIGFPE...\n");
    fflush(stdout);
    // send ourselves a floating point exception
    raise(SIGFPE);
    return 0;
}