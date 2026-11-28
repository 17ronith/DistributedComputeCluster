#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

int main(int argc, char *argv[]) {
    int steps = 30;
    if (argc > 1) {
        steps = atoi(argv[1]);
        if (steps < 0) steps = 0;
        if (steps > 1000) steps = 1000;
    }

    const char *ckpt_dir = getenv("OSN_CHECKPOINT_DIR");
    int start = 1;

    if (ckpt_dir != NULL) {
        /* Check for existing state file - resume from checkpoint */
        char state_path[4096];
        snprintf(state_path, sizeof(state_path), "%s/state", ckpt_dir);

        struct stat st;
        if (stat(state_path, &st) == 0) {
            FILE *f = fopen(state_path, "r");
            if (f != NULL) {
                int k;
                if (fscanf(f, "%d", &k) == 1) {
                    start = k;
                    fclose(f);
                } else {
                    fclose(f);
                    /* Garbage state - start from step 0 */
                    start = 1;
                }
            } else {
                /* Can't open - start from step 0 */
                start = 1;
            }
        } else {
            /* No state file - start from step 0 */
            start = 1;
        }

        /* Write initial state if we just started */
        {
            char tmp_path[4096];
            snprintf(tmp_path, sizeof(tmp_path), "%s/state.tmp", ckpt_dir);
            int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) {
                char buf[32];
                snprintf(buf, sizeof(buf), "%d", 0);
                write(fd, buf, strlen(buf));
                close(fd);
                /* Rename atomically */
                rename(tmp_path, state_path);
            }
        }
    }

    /* Run steps */
    for (int i = start; i <= steps; i++) {
        printf("step %d/%d\n", i, steps);
        fflush(stdout);

        /* Write checkpoint state atomically */
        if (ckpt_dir != NULL) {
            char state_path[4096];
            snprintf(state_path, sizeof(state_path), "%s/state", ckpt_dir);
            char tmp_path[4096];
            snprintf(tmp_path, sizeof(tmp_path), "%s/state.tmp", ckpt_dir);
            int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) {
                char buf[32];
                snprintf(buf, sizeof(buf), "%d", i);
                if (write(fd, buf, strlen(buf)) > 0) {
                    close(fd);
                    rename(tmp_path, state_path);
                } else {
                    close(fd);
                }
            }
        }

        sleep(1);
    }

    return 0;
}