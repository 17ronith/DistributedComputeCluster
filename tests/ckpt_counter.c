#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>

static volatile sig_atomic_t got_sigterm = 0;
static const char *ckpt_dir = NULL;
static int current_step = 0;

static void handle_sigterm(int signo) {
    (void)signo;
    got_sigterm = 1;
}

static void save_checkpoint(int step) {
    if (ckpt_dir == NULL) return;
    char state_path[4096];
    char tmp_path[4096];
    snprintf(state_path, sizeof(state_path), "%s/state", ckpt_dir);
    snprintf(tmp_path, sizeof(tmp_path), "%s/state.tmp", ckpt_dir);

    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;

    char buf[64];
    int len = snprintf(buf, sizeof(buf), "%d\n", step);
    if (write(fd, buf, (size_t)len) == len) {
        fsync(fd);
        close(fd);
        rename(tmp_path, state_path);
    } else {
        close(fd);
        unlink(tmp_path);
    }
}

int main(int argc, char *argv[]) {
    int N = 30;
    if (argc > 1) {
        N = atoi(argv[1]);
        if (N < 0) N = 0;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sigterm;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);

    ckpt_dir = getenv("OSN_CHECKPOINT_DIR");
    int start_step = 0;

    if (ckpt_dir == NULL) {
        printf("Running without checkpoints (OSN_CHECKPOINT_DIR unset)\n");
        fflush(stdout);
        start_step = 0;
    } else {
        char state_path[4096];
        snprintf(state_path, sizeof(state_path), "%s/state", ckpt_dir);

        FILE *f = fopen(state_path, "r");
        int resumed = 0;
        int k = -1;
        if (f != NULL) {
            if (fscanf(f, "%d", &k) == 1 && k >= 0) {
                resumed = 1;
                start_step = k;
            }
            fclose(f);
        }

        if (resumed) {
            printf("Resuming from checkpoint: step %d\n", start_step);
            fflush(stdout);
        } else {
            printf("Starting from step 0\n");
            fflush(stdout);
            start_step = 0;
            save_checkpoint(0);
        }
    }

    for (int i = start_step; i <= N; i++) {
        current_step = i;
        printf("step %d/%d\n", i, N);
        fflush(stdout);

        save_checkpoint(i);

        if (got_sigterm) {
            save_checkpoint(i);
            return 0;
        }

        if (i < N) {
            /* sleep 1s in small increments to be responsive to SIGTERM */
            for (int s = 0; s < 10; s++) {
                if (got_sigterm) {
                    save_checkpoint(i);
                    return 0;
                }
                usleep(100000);
            }
        }
    }

    return 0;
}
