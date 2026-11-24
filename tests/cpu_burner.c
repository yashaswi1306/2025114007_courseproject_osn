#include <stdio.h>

int main(void) {
    printf("Starting CPU burner loop...\n");
    fflush(stdout);
    // volatile so the compiler can't optimise the loop away
    volatile unsigned long x = 0;
    // never ends, RLIMIT_CPU or the wall clock check must stop us
    while (1) {
        x++;
    }
    return 0;
}