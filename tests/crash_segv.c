#include <signal.h>
#include <stdio.h>

int main(void) {
    printf("About to trigger SIGSEGV...\n");
    fflush(stdout);
    // send ourselves a segmentation fault
    raise(SIGSEGV);
    return 0;
}