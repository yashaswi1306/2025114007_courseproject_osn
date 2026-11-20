#include "scheduler.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// folders with normal system programs, these are already present on the worker so we don't ship them
static const char *system_dirs[] = {
    "/bin/", "/sbin/", "/usr/bin/", "/usr/sbin/",
    "/usr/local/bin/", "/usr/local/sbin/", "/opt/homebrew/bin/", NULL
};

// find a job using its id, return NULL if it doesn't exist or its slot has been reused
struct job *find_job(int id)
{
    // ids start from 1, so 0 and negative ids are always invalid
    if (id <= 0) {
        return NULL;
    }

    for (int i = 0; i < MAX_JOBS; i++) {
        // checking used is important because finished jobs can be recycled
        // and a recycled slot might now contain a completely different job
        if (sched.jobs[i].used && sched.jobs[i].id == id) {
            return &sched.jobs[i];
        }
    }
    return NULL;
}

// count how many jobs are currently queued (the queue limit only applies to these)
int count_queued(void)
{
    int count = 0;
    for (int i = 0; i < MAX_JOBS; i++) {
        if (sched.jobs[i].used && sched.jobs[i].state == JOB_QUEUED) {
            count++;
        }
    }
    return count;
}

// check if a job has reached a final state and cannot change anymore
int job_is_finished(const struct job *j)
{
    return j->state == JOB_COMPLETED || j->state == JOB_FAILED ||
           j->state == JOB_CANCELLED || j->state == JOB_FAILED_PERMANENT;
}

// send an event to all clients logged in as this user
void notify_user(const char *user, const char *fmt, ...)
{
    // format the message just like printf
    char text[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);

    // a user can have multiple clients connected, notify all of them
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &sched.clients[i];
        if (c->used && c->fd >= 0 && strcmp(c->name, user) == 0) {
            queue_text(&c->out, MSG_SCHED_EVENT, text);
        }
    }
}

// jobs that were held because of this job can be released now
void release_held_jobs(int job_id)
{
    for (int i = 0; i < MAX_JOBS; i++) {
        if (sched.jobs[i].used && sched.jobs[i].held_for == job_id) {
            sched.jobs[i].held_for = 0;
        }
    }
}

// check if a program can be run directly by its path on the worker
static int is_system_program(const char *path)
{
    // no slash means just a program name, the worker can find it using its own PATH
    if (strchr(path, '/') == NULL) {
        return 1;
    }

    // programs inside these folders are already available on the worker
    for (int i = 0; system_dirs[i] != NULL; i++) {
        if (strncmp(path, system_dirs[i], strlen(system_dirs[i])) == 0) {
            return 1;
        }
    }
    return 0;
}

// check if another job has already calculated the hash for this exact same file
static struct job *job_with_same_file(const struct job *me, int size, long long mtime)
{
    for (int i = 0; i < MAX_JOBS; i++) {
        struct job *other = &sched.jobs[i];

        // skip ourselves, unused slots and jobs that don't have a file to ship
        if (other == me || !other->used || !other->ship_file) {
            continue;
        }

        // same path, size and modification time means we can reuse the hash
        if (strcmp(other->binary, me->binary) == 0 &&
            other->file_size == size && other->file_mtime == mtime) {
            return other;
        }
    }
    return NULL;
}

// check if we need to ship the executable and calculate its hash (spec 13)
void update_file_info(struct job *j)
{
    struct stat st;

    // system programs already exist on the worker, so only local executables
    // that are readable regular files need to be transferred
    int can_ship = !is_system_program(j->binary) &&
                   stat(j->binary, &st) == 0 &&
                   S_ISREG(st.st_mode) &&
                   access(j->binary, R_OK) == 0;

    // if the file cannot be shipped, the worker has to resolve the path itself
    if (!can_ship) {
        j->ship_file = 0;
        j->hash[0] = '\0';
        j->file_size = 0;
        return;
    }

    int size = (int)st.st_size;
    long long mtime = file_mtime_ns(&st);

    // size and modification time act as a cheap change detector
    // if neither changed, we can reuse the hash from the previous check
    if (j->ship_file && j->file_size == size && j->file_mtime == mtime) {
        return;
    }

    // another job might already have hashed this exact file
    // reusing its hash avoids reading potentially large executables again
    struct job *same = job_with_same_file(j, size, mtime);
    if (same != NULL) {
        strcpy(j->hash, same->hash);
    } else if (sha1_file(j->binary, j->hash, NULL) < 0) {
        // the file may have become inaccessible between stat/access and hashing
        // in that case, fall back to executing it by path
        j->ship_file = 0;
        j->hash[0] = '\0';
        return;
    }

    // save the metadata along with the hash so future checks can skip hashing
    j->ship_file = 1;
    j->file_size = size;
    j->file_mtime = mtime;
}

// remove an old finished job so that its slot can be reused
static void recycle_job(struct job *old)
{
    // remove this job from the dependency lists of jobs that are still waiting
    for (int i = 0; i < MAX_JOBS; i++) {
        struct job *j = &sched.jobs[i];
        if (!j->used || j->state != JOB_WAITING) {
            continue;
        }

        for (int d = 0; d < j->num_deps; d++) {
            if (j->deps[d] == old->id) {
                // replace this dependency with the last one and check the same position again
                // this avoids shifting the entire array after every removal
                j->deps[d] = j->deps[j->num_deps - 1];
                j->num_deps--;
                d--;
            }
        }
    }

    // free dynamically allocated memory and reset the entire slot
    free(old->log);
    free(old->ckpt);
    memset(old, 0, sizeof(*old));
}

// find an empty slot, or recycle the oldest finished job if the table is full
static struct job *free_job_slot(void)
{
    // always prefer a genuinely unused slot
    for (int i = 0; i < MAX_JOBS; i++) {
        if (!sched.jobs[i].used) {
            return &sched.jobs[i];
        }
    }

    // if the table is full, only finished jobs are safe to remove
    // unfinished jobs may still be running, waiting on dependencies or needed by clients
    struct job *oldest = NULL;
    for (int i = 0; i < MAX_JOBS; i++) {
        struct job *j = &sched.jobs[i];
        if (j->used && job_is_finished(j) &&
            (oldest == NULL || j->id < oldest->id)) {
            oldest = j;
        }
    }

    // recycle the job with the smallest id, which is the oldest submitted job
    if (oldest != NULL) {
        recycle_job(oldest);
    }

    // if no job has finished yet, the table is full and submission must fail
    return oldest;
}

// create a new job using the user's submit request
struct job *new_job(const char *user, const struct msg_submit_req *req,
                    const int *deps, int num_deps, int cron_id)
{
    struct job *j = free_job_slot();
    if (j == NULL) {
        return NULL;
    }

    // reset the slot and assign a fresh id
    memset(j, 0, sizeof(*j));
    j->used = 1;
    j->id = sched.next_job_id;
    sched.next_job_id++;

    // copy the strings into the job structure
    snprintf(j->user, sizeof(j->user), "%s", user);
    snprintf(j->binary, sizeof(j->binary), "%s", req->binary);
    snprintf(j->args, sizeof(j->args), "%s", req->args);
    snprintf(j->exec_name, sizeof(j->exec_name), "%s", file_name_part(req->binary));

    // copy all the resource and scheduling options from the request
    j->cores = req->cores;
    j->ram_mb = req->ram_mb;
    j->gpu = req->gpu;
    j->time_sec = req->time_sec;
    j->prio = req->prio;
    j->eff_prio = req->prio;
    j->group_id = req->group_id;
    j->preemptible = req->preemptible;
    j->cron_id = cron_id;
    j->queued_since = time(NULL);

    // copy the dependencies into the job
    for (int i = 0; i < num_deps && i < MAX_DEPS; i++) {
        j->deps[i] = deps[i];
        j->num_deps++;
    }

    // jobs with dependencies have to wait, all other jobs can enter the queue directly
    if (j->num_deps > 0) {
        j->state = JOB_WAITING;
    } else {
        j->state = JOB_QUEUED;
    }

    // calculate the executable hash now instead of doing it later during scheduling
    update_file_info(j);
    return j;
}

// keep the last 64 KB of output for each job and forward new output to clients following it
void save_job_output(struct job *j, const char *text, int len)
{
    if (len <= 0) {
        return;
    }

    // allocate the buffer only when the job actually produces output
    if (j->log == NULL) {
        j->log = malloc(LOG_KEEP_BYTES + 1);
        if (j->log == NULL) {
            return;
        }
        j->log_len = 0;
    }

    if (len >= LOG_KEEP_BYTES) {
        // incoming output is larger than the entire buffer, so all previous output
        // can be discarded and only the last 64 KB of the new output is retained
        memcpy(j->log, text + len - LOG_KEEP_BYTES, LOG_KEEP_BYTES);
        j->log_len = LOG_KEEP_BYTES;
    } else {
        // calculate how many bytes need to be removed from the beginning
        // to make room for the incoming output without exceeding the limit
        int extra = j->log_len + len - LOG_KEEP_BYTES;
        if (extra > 0) {
            // memmove handles overlapping memory regions, which can happen here
            memmove(j->log, j->log + extra, (size_t)(j->log_len - extra));
            j->log_len -= extra;
        }

        // append the new output after the remaining old output
        memcpy(j->log + j->log_len, text, (size_t)len);
        j->log_len += len;
    }

    // keep the buffer null-terminated as well, since it is stored as a string
    j->log[j->log_len] = '\0';

    // live followers receive only the new chunk instead of repeatedly requesting the entire log
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &sched.clients[i];
        if (c->used && c->fd >= 0 && c->follow_job == j->id) {
            queue_packet(&c->out, MSG_SCHED_LOG_CHUNK, text, len);
        }
    }
}

// notify clients following a job that it has finished
void end_log_followers(int job_id)
{
    char footer[64];
    snprintf(footer, sizeof(footer), "-- Job %d finished --", job_id);

    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &sched.clients[i];
        if (c->used && c->fd >= 0 && c->follow_job == job_id) {
            // stop following the job and send the prompt back
            c->follow_job = 0;
            queue_text(&c->out, MSG_SCHED_LOG_EOF, footer);
        }
    }
}

// check the dependencies of a waiting job: 1 = all done, -1 = one failed, 0 = still waiting
static int deps_status(const struct job *j, int *bad_dep)
{
    int all_done = 1;
    for (int d = 0; d < j->num_deps; d++) {
        struct job *dep = find_job(j->deps[d]);

        // a dependency that no longer exists has already been cleaned up after finishing
        if (dep == NULL) {
            continue;
        }

        // if even one dependency failed, this job cannot run
        if (dep->state == JOB_FAILED || dep->state == JOB_FAILED_PERMANENT ||
            dep->state == JOB_CANCELLED) {
            *bad_dep = dep->id;
            return -1;
        }

        // at least one dependency is not completed yet
        if (dep->state != JOB_COMPLETED) {
            all_done = 0;
        }
    }
    return all_done;
}

// check waiting jobs and move them forward when their dependencies are resolved (spec 8)
void check_dependencies(void)
{
    // resolving one dependency can cause another waiting job to become ready
    // or cancelled, so repeat the scan until an entire pass makes no changes
    int changed = 1;
    while (changed) {
        changed = 0;

        for (int i = 0; i < MAX_JOBS; i++) {
            struct job *j = &sched.jobs[i];
            if (!j->used || j->state != JOB_WAITING) {
                continue;
            }

            int bad_dep = 0;
            int result = deps_status(j, &bad_dep);

            if (result < 0) {
                // a failed dependency makes successful execution impossible
                // cancellation can cascade to jobs that depend on this one
                j->state = JOB_CANCELLED;
                snprintf(j->reason, sizeof(j->reason),
                         "Cancelled because dependency Job %d failed/cancelled.", bad_dep);
                log_line("[SCHEDULER] Job %d WAITING -> CANCELLED (dependency Job %d failed)",
                         j->id, bad_dep);
                notify_user(j->user, "[Event] Job %d CANCELLED (dependency Job %d failed).",
                            j->id, bad_dep);
                end_log_followers(j->id);
                changed = 1;
            } else if (result == 1) {
                // all dependencies have completed successfully, so this job
                // can finally enter the normal scheduling queue
                j->state = JOB_QUEUED;
                j->queued_since = time(NULL);
                log_line("[SCHEDULER] Job %d WAITING -> QUEUED (dependencies satisfied)", j->id);
                notify_user(j->user,
                            "[Event] Job %d moved from WAITING to QUEUED (dependency satisfied).",
                            j->id);
                changed = 1;
            }
        }
    }
}

// runs every second and creates a new job for each cron template that is due (spec 12)
void cron_tick(void)
{
    time_t now = time(NULL);

    for (int i = 0; i < MAX_CRONS; i++) {
        struct cron *t = &sched.crons[i];

        // ignore unused, inactive or not-yet-due cron templates
        if (!t->used || !t->active || now < t->next_due) {
            continue;
        }

        // schedule the next run relative to now, even if the previous run is still active
        t->next_due = now + t->every_sec;

        if (count_queued() >= MAX_QUEUE_LEN) {
            log_line("[SCHEDULER] Cron %d skipped a run, queue is full", t->id);
            continue;
        }

        // recreate the original submit request using the options stored in the template
        struct msg_submit_req req;
        memset(&req, 0, sizeof(req));
        strcpy(req.binary, t->binary);
        strcpy(req.args, t->args);
        req.cores = t->cores;
        req.ram_mb = t->ram_mb;
        req.gpu = t->gpu;
        req.time_sec = t->time_sec;
        req.prio = t->prio;
        req.group_id = t->group_id;
        req.preemptible = t->preemptible;

        // every cron run gets its own job id and is treated like a normal submitted job
        struct job *j = new_job(t->user, &req, NULL, 0, t->id);
        if (j == NULL) {
            log_line("[SCHEDULER] Cron %d skipped a run, job table is full", t->id);
            continue;
        }

        t->runs++;
        log_line("[SCHEDULER] Cron %d injected Job %d (run #%d) for user %s",
                 t->id, j->id, t->runs, t->user);
        notify_user(t->user, "[Event] Cron %d injected Job %d (run #%d).", t->id, j->id, t->runs);
    }
}
