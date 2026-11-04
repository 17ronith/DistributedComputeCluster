#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char *argv[]) {
    int s = 10;
    if (argc > 1) {
        s = atoi(argv[1]);
    }
    printf("Sleeper sleeping for %d seconds...\n", s);
    fflush(stdout);
    sleep(s);
    printf("Sleeper woke up normally.\n");
    return 0;
}
