#include <stdio.h>

int main(void) {
    printf("Exiting intentionally with status code 3\n");
    // any non-zero exit code counts as FAILED
    return 3;
}