#include <stdio.h>
#include <signal.h>

int main(void) {
    printf("Triggering SIGFPE...\n");
    fflush(stdout);
    raise(SIGFPE);
    return 0;
}
