#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    const char *target = "/etc/osn_forbidden_test";
    FILE *fp = fopen(target, "w");
    // this is what we want: the sandbox stopped the write
    if (fp == NULL) {
        fprintf(stderr, "Write blocked (%s): %s\n", target, strerror(errno));
        return 1;
    }
    // if we get here the job was not sandboxed
    fprintf(fp, "unexpected write\n");
    fclose(fp);
    return 0;
}