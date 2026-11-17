// everything the scheduler, worker and client must agree on: limits, states and message layouts
#ifndef CLUSTER_PROTOCOL_H
#define CLUSTER_PROTOCOL_H

// int32_t and friends, so struct sizes are the same on every machine
#include <stdint.h>

// udp discovery settings (spec 2C)
#define DEFAULT_DISCOVERY_PORT 9999                   // udp port used if -discovery-port is not given
#define DISCOVERY_REQUEST      "DISCOVER_SCHEDULER"   // text a worker or client broadcasts to find the scheduler
#define DISCOVERY_REPLY        "SCHEDULER_TCP_PORT"   // scheduler answers with this word followed by its tcp port
#define DISCOVERY_RETRIES      3                      // how many times we broadcast before giving up
#define DISCOVERY_WAIT_SEC     2                      // how long we wait for an answer after each broadcast

// how big our tables are
#define MAX_QUEUE_LEN     1024   // max QUEUED jobs at one time (spec 4A)
#define MAX_JOBS          2048   // job table size, old finished jobs get reused
#define MAX_WORKERS       64     // how many workers the scheduler can remember
#define MAX_CLIENTS       128    // how many clients can be logged in at once
#define MAX_CRONS         64     // how many cron templates we can hold
#define MAX_DEPS          64     // max jobs one job can depend on
#define MAX_WORKER_JOBS   64     // jobs one worker can run at once
#define MAX_CACHED_FILES  256    // programs a worker can report in its cache
#define MAX_ATTEMPTS      3      // retry limit when workers die (spec 4C)

// heartbeat timing (spec 4C)
#define HEARTBEAT_SEC      2     // worker sends a heartbeat this often
#define SUSPECT_AFTER_SEC  3     // this long without one and the worker is SUSPECTED
#define DEAD_AFTER_SEC     6     // this long without one (3 missed) and it is DEAD

// data sizes
#define LOG_KEEP_BYTES      (64 * 1024)         // last 64 KB of output per job (spec 6)
#define FILE_CHUNK_BYTES    16384               // binaries are sent in pieces this big
#define MAX_PACKET_BYTES    (4 * 1024 * 1024)   // bigger packets are treated as garbage
#define MAX_CKPT_BYTES      (1024 * 1024)       // checkpoints are meant to be small
#define MAX_CLIENT_BACKLOG  (8 * 1024 * 1024)   // client not reading this much data gets dropped
#define DEFAULT_CACHE_MB    512                 // worker cache size if OSN_CACHE_SIZE_MB is not set
#define JOB_NPROC_LIMIT     64                  // max processes for the nobody user (fork bomb guard)
#define JOB_FILE_LIMIT      (100 * 1024 * 1024) // biggest file a job may write (stops huge logs)

// string sizes
#define NAME_LEN  32     // username, 31 chars + '\0'
#define PATH_LEN  256    // program path or args
#define FILE_LEN  128    // just a file name
#define HASH_LEN  41     // sha1 hex, 40 chars + '\0'
#define TEXT_LEN  256    // short messages like a failure reason
#define BIG_PATH  1024   // paths we glue together ourselves

// scheduling algorithms, picked on the scheduler command line
enum sched_algo {
    ALGO_FIFO = 0,       // strictly oldest job first
    ALGO_PRIORITY = 1    // priority 1 first, with aging
};

// worker states (spec 4C and 9)
enum worker_state {
    WORKER_ALIVE = 0,      // healthy, can get new jobs
    WORKER_SUSPECTED = 1,  // missed a heartbeat, no new jobs for now
    WORKER_DEAD = 2,       // missed 3 heartbeats, its jobs were rescued
    WORKER_DRAINING = 3    // finishing its jobs and then leaving
};

// job states (spec section 1 table)
enum job_state {
    JOB_WAITING = 0,          // blocked on dependencies
    JOB_QUEUED = 1,           // waiting for a worker with free resources
    JOB_RUNNING = 2,          // running on a worker
    JOB_COMPLETED = 3,        // finished with exit code 0
    JOB_FAILED = 4,           // crashed, non-zero exit, timeout, etc
    JOB_CANCELLED = 5,        // cancelled by a user or a failed dependency
    JOB_LOST = 6,             // its worker died, about to be requeued or failed
    JOB_FAILED_PERMANENT = 7  // its worker died too many times
};

// how a job ended, sent by the worker
enum job_outcome {
    OUTCOME_COMPLETED = 0,  // exit code 0
    OUTCOME_FAILED = 1,     // anything that counts as a failure
    OUTCOME_CANCELLED = 2,  // we killed it because the user cancelled
    OUTCOME_PREEMPTED = 3,  // we killed it to make room for a priority 1 job
    OUTCOME_MIGRATED = 4    // we stopped it so it can move to another worker
};

// why the scheduler asks a worker to stop a job
enum stop_reason {
    STOP_CANCEL = 1,   // user typed cancel
    STOP_PREEMPT = 2,  // a priority 1 job needs the room
    STOP_MIGRATE = 3   // user typed migrate
};

// message types on the wire, the number goes in packet_header.type
enum msg_type {
    // worker -> scheduler
    MSG_WORKER_REGISTER   = 10,  // hello, here are my cores, ram and gpus
    MSG_WORKER_REG_ACK    = 11,  // scheduler's answer with our new worker id
    MSG_WORKER_CACHE_LIST = 12,  // hashes of programs in our cache folder
    MSG_WORKER_HEARTBEAT  = 13,  // i'm alive, plus live job numbers
    MSG_WORKER_DRAIN      = 14,  // i'm draining, don't send me new jobs

    // scheduler -> worker
    MSG_SCHED_EXEC_CACHED  = 20,  // you already have this program, not sending it
    MSG_SCHED_BINARY_CHUNK = 21,  // one piece of a program file
    MSG_SCHED_CKPT_DATA    = 22,  // saved checkpoint for the job that is about to start
    MSG_SCHED_ASSIGN_JOB   = 23,  // please run this job
    MSG_SCHED_STOP_JOB     = 24,  // please stop this job (cancel, preempt or migrate)

    // worker -> scheduler, about a job
    MSG_WORKER_CACHE_MISS = 25,  // the cached program you said i have is gone
    MSG_WORKER_JOB_OUTPUT = 26,  // new text the job printed
    MSG_WORKER_CHECKPOINT = 27,  // the job wrote a new checkpoint
    MSG_WORKER_JOB_DONE   = 28,  // the job ended, here is how

    // client -> scheduler
    MSG_CLIENT_LOGIN       = 40,  // first message, carries the username
    MSG_CLIENT_LOGIN_ACK   = 41,  // scheduler says the login worked
    MSG_CLIENT_NODES_REQ   = 42,  // nodes command
    MSG_CLIENT_SUBMIT_REQ  = 43,  // submit command
    MSG_CLIENT_STATUS_REQ  = 44,  // status <id>
    MSG_CLIENT_LOGS_REQ    = 45,  // logs <id> [-f]
    MSG_CLIENT_LOGS_UNSUB  = 46,  // Ctrl+C during logs -f, stop streaming
    MSG_CLIENT_CANCEL_REQ  = 47,  // cancel <id>
    MSG_CLIENT_MIGRATE_REQ = 48,  // migrate <id>
    MSG_CLIENT_CRONS_REQ   = 49,  // crons
    MSG_CLIENT_CANCEL_CRON = 50,  // cancel-cron <id>

    // scheduler -> client
    MSG_SCHED_REPLY     = 51,  // answer to a command
    MSG_SCHED_EVENT     = 52,  // [Event] line that can arrive any time
    MSG_SCHED_LOG_CHUNK = 53,  // some job output for a logs command
    MSG_SCHED_LOG_EOF   = 54   // end of the logs output
};

// every tcp message starts with this 8 byte header
struct packet_header {
    int32_t type;    // one of msg_type
    int32_t length;  // how many bytes of body come after the header
};

// worker -> scheduler: what this worker offers
struct msg_worker_register {
    int32_t cores;
    int32_t ram_mb;
    int32_t gpu;
};

// scheduler -> worker: the id we gave it
struct msg_worker_reg_ack {
    int32_t worker_id;
};

// worker -> scheduler: hashes of the programs in its cache folder
struct msg_worker_cache_list {
    int32_t count;                            // how many entries of hashes are used
    char hashes[MAX_CACHED_FILES][HASH_LEN];
};

// live numbers for one running job
struct msg_job_telemetry {
    int32_t job_id;
    int32_t current_ram_mb;  // resident memory right now
    int32_t peak_ram_mb;     // highest we've seen
    int32_t page_faults;
    double cpu_time;         // seconds of cpu used so far
};

// worker -> scheduler every 2 seconds
struct msg_worker_heartbeat {
    int32_t worker_id;
    int32_t cpu_load;        // 0 to 100, load average over our cores
    int32_t num_jobs;        // how many entries of jobs are used
    struct msg_job_telemetry jobs[MAX_WORKER_JOBS];
};

// scheduler -> worker: you already have this program
struct msg_exec_cached {
    int32_t job_id;
    char exec_name[FILE_LEN];
    char hash[HASH_LEN];
};

// sits in front of every piece of a binary we send
struct msg_binary_meta {
    int32_t job_id;
    char exec_name[FILE_LEN];  // file name to store it under
    char hash[HASH_LEN];       // sha1 of the whole file
    int32_t total_size;        // size of the whole file
    int32_t offset;            // where this piece starts, 0 means a new file
    int32_t chunk_len;         // how many bytes of file data follow
};

// sits in front of checkpoint bytes, both directions
struct msg_ckpt_header {
    int32_t job_id;
    int32_t data_len;
};

// scheduler -> worker: run this job
struct msg_assign_job {
    int32_t job_id;
    int32_t cores;
    int32_t ram_mb;
    int32_t gpu;
    int32_t time_limit;        // seconds of wall clock time allowed
    int32_t file_sent;         // 1 = program is in the cache, 0 = run binary by path
    int32_t has_checkpoint;    // 1 = a checkpoint was sent right before this
    char binary[PATH_LEN];     // path or command name, used when file_sent is 0
    char args[PATH_LEN];       // arguments for the program
    char exec_name[FILE_LEN];  // file name of the cached program
    char hash[HASH_LEN];       // sha1 of the cached program
};

// scheduler -> worker: stop this job
struct msg_stop_job {
    int32_t job_id;
    int32_t reason;  // one of stop_reason
};

// worker -> scheduler: i don't have the program after all
struct msg_cache_miss {
    int32_t job_id;
    char hash[HASH_LEN];
};

// sits in front of job output text
struct msg_job_output_hdr {
    int32_t job_id;
    int32_t text_len;
};

// worker -> scheduler: a job ended
struct msg_job_done {
    int32_t job_id;
    int32_t outcome;          // one of job_outcome
    int32_t peak_ram_mb;
    int32_t page_faults;
    double cpu_time;
    char reason[TEXT_LEN];    // plain words, like "Exited with code 3."
};

// client -> scheduler: first message after connecting
struct msg_client_login {
    char username[NAME_LEN];
};

// client -> scheduler: the submit command with all its flags
struct msg_submit_req {
    char binary[PATH_LEN];
    char args[PATH_LEN];
    int32_t cores;
    int32_t ram_mb;
    int32_t time_sec;
    int32_t prio;
    int32_t gpu;
    int32_t group_id;          // 0 means no group
    int32_t preemptible;       // 1 if -preemptible was given
    int32_t every_sec;         // > 0 means this is a cron template
    char depends_on[PATH_LEN]; // raw text like "1,2,g3"
};

// client -> scheduler: logs command
struct msg_logs_req {
    int32_t job_id;
    int32_t follow;  // 1 for logs -f
};

#endif