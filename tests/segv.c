#include <stdio.h>

int main(void) {
    printf("Triggering SIGSEGV via null pointer dereference...\n");
    fflush(stdout);
    volatile int *p = NULL;
    *p = 42;
    return 0;
}
