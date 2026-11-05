#ifndef PROTO_H
#define PROTO_H

#include <stdint.h>

// Structs are sent byte-for-byte, which only works if both machines store
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "proto.h assumes a little-endian machine"
#endif

// No hidden gaps inside structs, so they look the same on every machine.
#define OSN_PACKED __attribute__((packed))


// Numbers and limits from the spec


// Finding the scheduler (2C): try 3 times, wait 2 s each.
#define OSN_DISCOVERY_DEFAULT_PORT 9999
#define OSN_DISCOVERY_TIMEOUT_MS   2000
#define OSN_DISCOVERY_RETRIES      3
#define OSN_DISCOVERY_REQUEST      "OSN_DISCOVER v1"
#define OSN_DISCOVERY_REPLY        "OSN_SCHEDULER"   // reply is "OSN_SCHEDULER <port>"

#define OSN_QUEUE_CAPACITY      1024
#define OSN_RETRY_LIMIT         3      // tries before FAILED_PERMANENT
#define OSN_HEARTBEAT_MS        2000
#define OSN_SUSPECT_MISSES      1      // missed heartbeats -> SUSPECTED
#define OSN_DEAD_MISSES         3      // missed heartbeats -> DEAD
#define OSN_SCHED_TICK_MS       1000
#define OSN_AGING_SECONDS       10     // +1 priority per 10 s waiting
#define OSN_OUTPUT_POLL_MS      500
#define OSN_CHECKPOINT_POLL_MS  500
#define OSN_MIGRATE_GRACE_S     2      // polite stop, then force-kill after 2 s
#define OSN_LOG_BUFFER_BYTES    (64 * 1024)
#define OSN_QUOTA_PERCENT       50
#define OSN_NPROC_LIMIT         64
#define OSN_CACHE_DEFAULT_MB    512    // unless OSN_CACHE_SIZE_MB is set

#define OSN_MAX_USERNAME   31
#define OSN_MAX_NAME       256         // binary or command name
#define OSN_MAX_REASON     192         // failure reason text
#define OSN_SHA1_HEX       41          // 40 hex chars + end-of-string
#define OSN_MAX_LINE       4096
#define OSN_MAX_FRAME      (1u << 20)  // ==1 MB
#define OSN_FILE_CHUNK     (64 * 1024) // files are sent in 64 KB pieces


#define OSN_JOB_DIR_FMT        "/tmp/osn_job_%d"
#define OSN_CHECKPOINT_SUBDIR  "checkpoint"
#define OSN_CHECKPOINT_FILE    "state"
#define OSN_OUTPUT_FILE        "output.log"

// 
// States

enum job_state {
    JOB_QUEUED = 0,
    JOB_RUNNING,
    JOB_COMPLETED,
    JOB_FAILED,
    JOB_CANCELLED,
    JOB_WAITING,          // waiting on dependencies
    JOB_LOST,             // its worker died
    JOB_FAILED_PERMANENT,
};

enum worker_state {
    WORKER_ALIVE = 0,
    WORKER_SUSPECTED,
    WORKER_DEAD,
    WORKER_DRAINING,
};

// Why the worker killed a job. Shown to the user instead of a signal number.

enum kill_reason {
    KILL_CANCEL = 0,
    KILL_PREEMPT,
    KILL_MIGRATE,
    KILL_TIMEOUT,
    KILL_OOM,          // used too much memory (macOS)
    KILL_DISCONNECT,   // worker lost the scheduler
};

// Turn a state into text for printing.
static inline const char *job_state_name(enum job_state s) {
    switch (s) {
    case JOB_QUEUED: return "QUEUED";
    case JOB_RUNNING: return "RUNNING";
    case JOB_COMPLETED: return "COMPLETED";
    case JOB_FAILED: return "FAILED";
    case JOB_CANCELLED: return "CANCELLED";
    case JOB_WAITING: return "WAITING";
    case JOB_LOST: return "LOST";
    case JOB_FAILED_PERMANENT: return "FAILED_PERMANENT";
    }
    return "UNKNOWN";
}

static inline const char *worker_state_name(enum worker_state s) {
    switch (s) {
    case WORKER_ALIVE: return "ALIVE";
    case WORKER_SUSPECTED: return "SUSPECTED";
    case WORKER_DEAD: return "DEAD";
    case WORKER_DRAINING: return "DRAINING";
    }
    return "UNKNOWN";
}


// Text messages: client & scheduler


#define TXT_USER         "USER"
#define TXT_SUBMIT       "SUBMIT"
#define TXT_STATUS       "STATUS"
#define TXT_NODES        "NODES"
#define TXT_LOGS         "LOGS"
#define TXT_UNFOLLOW     "UNFOLLOW"
#define TXT_CANCEL       "CANCEL"
#define TXT_MIGRATE      "MIGRATE"
#define TXT_CRONS        "CRONS"
#define TXT_CANCEL_CRON  "CANCEL_CRON"

#define TXT_WELCOME      "WELCOME"
#define TXT_OK           "OK"
#define TXT_ERR          "ERR"
#define TXT_QUEUE_FULL   "QUEUE_FULL"
#define TXT_LINE         "LINE"
#define TXT_END          "END"
#define TXT_EVENT        "EVENT"
#define TXT_LOGDATA      "LOGDATA"
#define TXT_LOGEND       "LOGEND"
#define TXT_SUBMITTED    "SUBMITTED"
#define TXT_CRON         "CRON"

#define TXT_WORKER_HELLO "OSN_WORKER"   // worker's first line, then binary frames

// Binary messages: worker & scheduler

enum msg_type {
    // worker -> scheduler
    MSG_REGISTER = 1,
    MSG_HEARTBEAT,          // + one job_telem per running job
    MSG_JOB_OUTPUT,         // msg_job_hdr + raw output bytes
    MSG_JOB_DONE,
    MSG_CACHE_INVENTORY,    // + list of cached file hashes
    MSG_CACHE_MISS,
    MSG_CHECKPOINT_UP,      // a job wrote a new checkpoint
    MSG_DRAIN,              // worker is shutting down gracefully

    // scheduler -> worker
    MSG_REGISTER_ACK = 100,
    MSG_ASSIGN_JOB,
    MSG_KILL_JOB,
    MSG_FILE_BEGIN,
    MSG_FILE_CHUNK,         // raw file bytes
    MSG_FILE_END,
    MSG_CACHED_HINT,
    MSG_CHECKPOINT_DATA,    // restore this checkpoint before starting
};

// A file's SHA-1 fingerprint, as text.
struct sha1_hex {
    char hex[OSN_SHA1_HEX];
} OSN_PACKED;

struct msg_register {
    uint32_t cores;
    uint32_t ram_mb;
    uint32_t gpu;
} OSN_PACKED;

struct msg_register_ack {
    uint32_t worker_id;
} OSN_PACKED;

// Live numbers for one running job, sent with every heartbeat.
struct job_telem {
    int32_t  job_id;
    uint64_t rss_kb;        // memory in use now
    uint64_t peak_kb;       // most memory ever used
    uint64_t faults;        // page faults
    uint64_t cpu_ms;        // CPU time used
} OSN_PACKED;

struct msg_heartbeat {
    uint32_t cpu_load_pct;  // how busy the worker is, 0-100
    uint32_t njobs;         // how many job_telem follow
} OSN_PACKED;

// Goes in front of raw bytes that belong to a job (e.g. its output).
struct msg_job_hdr {
    int32_t job_id;
} OSN_PACKED;

struct msg_job_done {
    int32_t  job_id;
    int32_t  ok;            // 1 = COMPLETED, 0 = FAILED
    int32_t  exit_code;     // -1 if it didn't exit normally
    int32_t  signal;        // 0 if it wasn't killed by a signal
    uint64_t peak_kb;
    char     reason[OSN_MAX_REASON];  // why it failed, "" if ok
} OSN_PACKED;

// Flags for msg_assign_job.flags
#define JOBF_HAS_BINARY     0x1   // run a file from the cache
#define JOBF_HAS_CHECKPOINT 0x2   // a checkpoint was sent first
#define JOBF_PREEMPTIBLE    0x4

struct msg_assign_job {
    int32_t  job_id;
    uint32_t cores;
    uint32_t ram_mb;
    uint32_t time_s;
    uint32_t gpu;
    uint32_t prio;
    uint32_t flags;
    char     sha1[OSN_SHA1_HEX];   // empty unless JOBF_HAS_BINARY
    char     name[OSN_MAX_NAME];   // file name, or a command like "ls"
} OSN_PACKED;

struct msg_kill_job {
    int32_t  job_id;
    uint32_t reason;        // an enum kill_reason
} OSN_PACKED;

struct msg_file_begin {
    char     sha1[OSN_SHA1_HEX];
    char     name[OSN_MAX_NAME];
    uint64_t size;
} OSN_PACKED;

struct msg_cache_ref {
    int32_t job_id;
    char    sha1[OSN_SHA1_HEX];
} OSN_PACKED;

struct msg_inventory {
    uint32_t count;         // how many sha1_hex follow
} OSN_PACKED;

struct msg_checkpoint {
    int32_t  job_id;
    uint32_t seq;           // checkpoint number
    uint32_t size;          // bytes of data that follow
} OSN_PACKED;

#endif