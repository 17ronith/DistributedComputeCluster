#ifndef DIAG_H
#define DIAG_H

#include <stdint.h>
#include "../common/proto.h"

const char *build_diagnosis(int id, int ok, int exit_code, int signal_number,
                            unsigned long peak_kb, int time_s, int ram_mb,
                            int has_kill_reason, enum kill_reason kill_reason,
                            uint64_t cpu_ms);

#endif /* DIAG_H */
