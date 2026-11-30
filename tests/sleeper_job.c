#include <stdio.h>
#include <unistd.h>

int main(void) {
    for (int i = 1; i <= 30; i++) {
        printf("sleeper tick %d\n", i);
        // flush so each tick reaches output.log right away
        fflush(stdout);
        // sleeping uses no cpu, so only the wall clock limit can stop us
        sleep(1);
    }
    return 0;
}