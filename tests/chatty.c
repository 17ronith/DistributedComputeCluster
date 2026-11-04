#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <time.h>

int main(int argc, char *argv[]) {
    int count = 25;
    if (argc > 1) {
        count = atoi(argv[1]);
    }

    printf("Chatty job starting, will print %d lines every 200ms\n", count);
    fflush(stdout);

    for (int i = 1; i <= count; i++) {
        time_t t = time(NULL);
        struct tm tm_b;
        localtime_r(&t, &tm_b);
        printf("[%02d:%02d:%02d] Chatty line #%d of %d\n",
               tm_b.tm_hour, tm_b.tm_min, tm_b.tm_sec, i, count);
        fflush(stdout);
        usleep(200000); /* 200 ms */
    }

    printf("Chatty job completed all output.\n");
    return 0;
}
