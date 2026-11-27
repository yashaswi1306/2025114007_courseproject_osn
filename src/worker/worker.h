// worker data structures and the functions each worker file provides
#ifndef WORKER_H
#define WORKER_H

#include "cluster_protocol.h"
#include "net_utils.h"
#include <stdio.h>
#include <sys/types.h>

// why the worker itself killed a job, so we can report it in plain words
enum kill_reason {
    KILL_NONE = 0,      // we didn't kill it, it ended on its own
    KILL_TIMEOUT = 1,   // ran longer than -time
    KILL_MEMORY = 2,    // used more than -ram (mac check)
    KILL_CANCEL = 3,    // user cancelled it
    KILL_PREEMPT = 4,   // a priority 1 job needed the room
    KILL_MIGRATE = 5    // it is moving to another worker
};

// one job running on this worker
struct running_job {
    int used;                    // 1 if this slot holds a job
    int job_id;
    pid_t pid;                   // the child process running the program
    int cores;
    int ram_mb;
    int gpu;
    int time_limit;              // seconds of wall clock time allowed
    long long start_ms;          // when we started it, for the wall clock check

    int log_fd;                  // we read output.log through this
    char dir[64];                // /tmp/osn_job_<id>
    char ckpt_dir[96];           // /tmp/osn_job_<id>/checkpoint
    char hash[HASH_LEN];         // program it runs, so the cache won't delete it

    // last checkpoint file we sent, to spot changes (spec 14)
    long long ckpt_mtime;
    long long ckpt_size;
    long long ckpt_inode;

    // live numbers we send in heartbeats (spec 5D)
    int current_ram_mb;
    int peak_ram_mb;
    int page_faults;
    double cpu_time;

    int kill_reason;             // one of kill_reason
    long long sigterm_ms;        // when we sent SIGTERM for a migration
};

// a binary arriving from the scheduler in chunks
struct incoming_file {
    int active;                  // 1 while a file is being received
    char name[FILE_LEN];         // file name to save it as
    char hash[HASH_LEN];         // expected sha1, checked at the end
    char tmp_path[BIG_PATH];     // where we write it until it's complete
    FILE *fp;                    // open temp file
    int total_size;              // full size we expect
    int received;                // bytes written so far
};

// checkpoint the scheduler sent us, used when the job starts
struct saved_ckpt {
    int valid;                   // 1 if data holds a checkpoint
    int job_id;                  // job it belongs to
    char *data;
    int len;
};

// everything the worker knows
struct worker_info {
    int id;                      // given by the scheduler when we register
    int fd;                      // tcp connection to the scheduler
    int discovery_port;
    int has_fallback;            // 1 if an ip and port were given on the command line
    char fallback_ip[64];
    int fallback_port;

    // what we offer, after clamping to the real hardware
    int total_cores;
    int total_ram_mb;
    int total_gpu;

    int is_root;                 // started with sudo, so we can switch jobs to nobody
    int draining;                // 1 after drain or Ctrl+C

    char cache_dir[PATH_LEN];    // folder for cached programs
    long long cache_limit;       // max bytes the cache folder may use

    struct running_job jobs[MAX_WORKER_JOBS];
    struct saved_ckpt ckpt;
    struct incoming_file file;
};

// the one worker, lives in main.c
extern struct worker_info me;

// sandbox_exec.c
void start_job(const struct msg_assign_job *a);  // set up the job folder and fork it
void remove_job_dir(const char *dir);            // delete /tmp/osn_job_<id>
void kill_all_jobs(void);                        // kill everything, used on disconnect

// monitor_telemetry.c
void check_jobs(void);                           // output, limits, usage and finished jobs
void stop_job(int job_id, int reason);           // scheduler asked us to stop one
int count_jobs(void);                            // how many jobs are running
void send_heartbeat(void);                       // the 2 second heartbeat

// cache_ckpt.c
void setup_cache(void);                                              // pick cache folder and limit
int find_cached_file(const char *hash, char *path_out, size_t path_size);  // look up by hash
void send_cache_list(void);                                          // tell the scheduler what we have
void on_file_chunk(const struct packet_header *hdr);                 // a piece of a binary arrived
void on_checkpoint_data(const struct packet_header *hdr);            // a saved checkpoint arrived
void check_checkpoint(struct running_job *job);                      // send new checkpoints up
void forget_partial_downloads(void);                                 // reset after a disconnect

#endif