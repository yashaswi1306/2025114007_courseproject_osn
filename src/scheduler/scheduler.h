// scheduler data structures and the functions each scheduler file provides
#ifndef SCHEDULER_H
#define SCHEDULER_H

#include "cluster_protocol.h"
#include "net_utils.h"
#include <stddef.h>
#include <time.h>

// bytes waiting to be written to one socket, so we never block on a slow reader
struct outbox {
    char *data;    // the waiting bytes, NULL until we first need it
    size_t used;   // bytes stored in data
    size_t sent;   // bytes of those already written to the socket
    size_t size;   // space allocated for data
};

// one job, from submit until it is recycled
struct job {
    int used;                    // 1 if this table slot holds a job
    int id;                      // job id the user sees, starts at 1
    char user[NAME_LEN];         // who submitted it, only they get its events
    char binary[PATH_LEN];       // path or command name
    char args[PATH_LEN];         // extra arguments for the program
    char exec_name[FILE_LEN];    // just the file name part of binary

    // info for shipping the program file to workers (spec 13)
    int ship_file;               // 1 = send the file, 0 = worker runs it by name
    char hash[HASH_LEN];         // sha1 of the file, empty if not shipped
    int file_size;               // size of the file in bytes
    long long file_mtime;        // so we only re-hash when the file changes

    // what the job asked for
    int cores;
    int ram_mb;
    int gpu;
    int time_sec;
    int prio;                    // priority the user asked for
    int eff_prio;                // priority after aging

    time_t queued_since;         // when it last entered QUEUED, used for aging
    int state;                   // one of job_state
    int worker_id;               // 0 means not on a worker
    int attempts;                // how many times it has been started

    // dependencies (spec 8)
    int group_id;                // 0 means no group
    int deps[MAX_DEPS];          // job ids this job waits for
    int num_deps;                // how many entries of deps are used

    // preemption and quota (spec 10 and 11)
    int preemptible;
    int preempt_pending;         // we told the worker to kill it for a priority 1 job
    int held_for;                // preempted job waits until this job has started
    int quota_logged_for;        // so the quota skip line is only logged once

    int cron_id;                 // template that made it, 0 if a normal submit
    int migrate_pending;         // we told the worker to stop it for migration
    int avoid_worker;            // worker it just migrated off

    // checkpoints (spec 14)
    char *ckpt;                  // latest checkpoint bytes
    int ckpt_len;
    int ckpt_count;              // how many checkpoints we've received
    time_t ckpt_time;            // when the latest one arrived

    // live numbers from heartbeats (spec 5D)
    int current_ram_mb;
    int peak_ram_mb;
    int page_faults;
    double cpu_time;
    char reason[TEXT_LEN];       // why it failed or got cancelled

    char *log;                   // last 64 KB of output
    int log_len;                 // bytes used in log
};

// one worker machine as the scheduler sees it
struct worker {
    int used;                    // 1 if this table slot holds a worker
    int id;                      // worker id, starts at 1001
    int fd;                      // -1 once the connection is gone
    int state;                   // one of worker_state
    time_t last_heartbeat;       // when we last heard from it

    // capacity, free goes down when we start a job and up when it ends
    int total_cores;
    int free_cores;
    int total_ram_mb;
    int free_ram_mb;
    int total_gpu;
    int free_gpu;

    int cpu_load;                // 0 to 100, from its last heartbeat
    int running_jobs;            // jobs we have placed on it
    int reserved_for;            // a priority 1 job we preempted for, others keep off

    // hashes of the programs it has cached (spec 13)
    int num_cached;
    char cached[MAX_CACHED_FILES][HASH_LEN];

    struct outbox out;           // bytes waiting to be sent to it
};

// one logged in client connection
struct client {
    int used;                    // 1 if this slot holds a client
    int fd;
    char name[NAME_LEN];         // username, two clients may share one
    int follow_job;              // job id for logs -f, 0 if none
    struct outbox out;           // bytes waiting to be sent to it
};

// a recurring job template made with submit -every (spec 12)
struct cron {
    int used;                    // 1 if this slot holds a template
    int id;                      // template id, separate numbering from jobs
    int active;                  // 0 once cancel-cron was used
    char user[NAME_LEN];
    char binary[PATH_LEN];
    char args[PATH_LEN];
    int cores;
    int ram_mb;
    int gpu;
    int time_sec;
    int prio;
    int group_id;
    int preemptible;
    int every_sec;               // seconds between copies
    int runs;                    // how many copies we've made
    time_t next_due;             // when the next copy goes in
};

// everything the scheduler knows
struct scheduler {
    int port;                    // tcp port from the command line
    int discovery_port;          // udp port for discovery
    int algo;                    // ALGO_FIFO or ALGO_PRIORITY
    int listen_fd;               // tcp socket we accept on
    int udp_fd;                  // udp socket for discovery

    // next id to hand out for each kind of thing
    int next_worker_id;
    int next_job_id;
    int next_cron_id;

    struct worker workers[MAX_WORKERS];
    struct client clients[MAX_CLIENTS];
    struct job jobs[MAX_JOBS];
    struct cron crons[MAX_CRONS];
};

// the one scheduler, lives in main.c
extern struct scheduler sched;

// outbox.c
void queue_packet(struct outbox *ob, int type, const void *data, int length);  // add a packet to send later
void queue_text(struct outbox *ob, int type, const char *text);                // same, for a string
int flush_outbox(int fd, struct outbox *ob);                                   // write what the socket accepts
size_t outbox_waiting(const struct outbox *ob);                                // bytes not sent yet
void free_outbox(struct outbox *ob);                                           // throw everything away

// worker_registry.c
struct worker *find_worker(int id);
int worker_has_file(const struct worker *w, const char *hash);
void worker_add_file(struct worker *w, const char *hash);
void worker_forget_file(struct worker *w, const char *hash);
void give_back_resources(struct worker *w, const struct job *j);
void register_worker(int fd, const struct msg_worker_register *reg);
void handle_worker_message(struct worker *w, const struct packet_header *hdr);
void worker_disconnected(struct worker *w);
void check_heartbeats(void);

// job_manager.c
struct job *find_job(int id);
struct job *new_job(const char *user, const struct msg_submit_req *req,
                    const int *deps, int num_deps, int cron_id);
int count_queued(void);
int job_is_finished(const struct job *j);
void update_file_info(struct job *j);
void save_job_output(struct job *j, const char *text, int len);
void end_log_followers(int job_id);
void notify_user(const char *user, const char *fmt, ...);
void release_held_jobs(int job_id);
void check_dependencies(void);
void cron_tick(void);

// scheduler_pass.c
void schedule_jobs(void);
void send_job_to_worker(struct job *j, struct worker *w);

// client_handler.c
void login_client(int fd, const struct msg_client_login *login);
void handle_client_message(struct client *c, const struct packet_header *hdr);
void client_disconnected(struct client *c);

// client_queries.c
void do_nodes(struct client *c);
void do_status(struct client *c, int job_id);
void do_logs(struct client *c, int job_id, int follow);
void do_cancel(struct client *c, int job_id);
void do_migrate(struct client *c, int job_id);
void do_crons(struct client *c);
void do_cancel_cron(struct client *c, int cron_id);

#endif
