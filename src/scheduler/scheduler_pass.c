#include "scheduler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// count the total cores available across all workers that aren't dead
static int cluster_cores(void)
{
    int total = 0;
    for (int i = 0; i < MAX_WORKERS; i++) {
        struct worker *w = &sched.workers[i];
        if (w->used && w->state != WORKER_DEAD) {
            total += w->total_cores;
        }
    }
    return total;
}

// count how many cores are currently being used by this user's running jobs
static int cores_held_by(const char *user)
{
    int held = 0;
    for (int i = 0; i < MAX_JOBS; i++) {
        struct job *j = &sched.jobs[i];
        if (j->used && j->state == JOB_RUNNING && strcmp(j->user, user) == 0) {
            held += j->cores;
        }
    }
    return held;
}

// check if a user is using more than half of the cluster's cores (spec 11)
static int over_quota(const char *user)
{
    int total = cluster_cores();

    // no workers available means there is no quota to compare against
    if (total == 0) {
        return 0;
    }

    // multiply by 2 instead of dividing to avoid dealing with fractions
    // exactly 50% is allowed, only values above that count as over quota
    return cores_held_by(user) * 2 > total;
}

// check if a worker is alive, connected and has enough free resources for this job
static int worker_can_take(const struct worker *w, const struct job *j)
{
    // SUSPECTED, DEAD and DRAINING workers should not receive new jobs
    if (!w->used || w->state != WORKER_ALIVE || w->fd < 0) {
        return 0;
    }

    // all three resource requirements must be satisfied
    return w->free_cores >= j->cores &&
           w->free_ram_mb >= j->ram_mb &&
           w->free_gpu >= j->gpu;
}

// check if a worker is reserved for another priority 1 job that hasn't started yet (spec 10)
static int reserved_for_other(struct worker *w, const struct job *j)
{
    // no reservation, or this worker is reserved for the job we're checking
    if (w->reserved_for == 0 || w->reserved_for == j->id) {
        return 0;
    }

    // reservations only matter while the priority 1 job is still queued
    // if it has started or disappeared, the worker can be used again
    struct job *vip = find_job(w->reserved_for);
    if (vip == NULL || vip->state != JOB_QUEUED) {
        w->reserved_for = 0;
        return 0;
    }
    return 1;
}

// compare two workers and decide which one is better for this job (spec 4D + 13)
static int better_worker(const struct worker *a, const struct worker *b,
                         const struct job *j, char *why, size_t why_size)
{
    // 1. an idle worker is preferred because the job can start without competing with other jobs
    int a_idle = (a->running_jobs == 0);
    int b_idle = (b->running_jobs == 0);
    if (a_idle != b_idle) {
        snprintf(why, why_size, "idle vs busy");
        return a_idle;
    }

    // 2. prefer a worker that already has the executable cached
    // this avoids transferring the same binary again
    int a_cached = j->ship_file && worker_has_file(a, j->hash);
    int b_cached = j->ship_file && worker_has_file(b, j->hash);
    if (a_cached != b_cached) {
        if (a_idle) {
            snprintf(why, why_size, "binary cached vs not cached, both idle");
        } else {
            snprintf(why, why_size, "binary cached vs not cached, both busy");
        }
        return a_cached;
    }

    // 3. if both are equally idle and have the same cache status, prefer lower CPU usage
    if (a->cpu_load != b->cpu_load) {
        snprintf(why, why_size, "CPU %d%% vs %d%%", a->cpu_load, b->cpu_load);
        return a->cpu_load < b->cpu_load;
    }

    // 4. if CPU load is also equal, prefer the worker handling fewer jobs
    if (a->running_jobs != b->running_jobs) {
        snprintf(why, why_size, "fewer running jobs: %d vs %d", a->running_jobs, b->running_jobs);
        return a->running_jobs < b->running_jobs;
    }

    // all criteria are equal, so use the worker with the smaller id for a consistent choice
    snprintf(why, why_size, "all equal, lower worker id");
    return a->id < b->id;
}

// send the executable to a worker in chunks instead of sending the entire file in one packet
static int send_file(struct worker *w, const struct job *j)
{
    FILE *fp = fopen(j->binary, "rb");
    if (fp == NULL) {
        return -1;
    }

    // each packet contains a small header followed by at most 16 KB of file data
    char packet[sizeof(struct msg_binary_meta) + FILE_CHUNK_BYTES];
    struct msg_binary_meta meta;
    memset(&meta, 0, sizeof(meta));
    meta.job_id = j->id;
    strcpy(meta.exec_name, j->exec_name);
    strcpy(meta.hash, j->hash);
    meta.total_size = j->file_size;
    meta.offset = 0;

    while (1) {
        // read the next chunk directly after the header space in the packet
        size_t n = fread(packet + sizeof(meta), 1, FILE_CHUNK_BYTES, fp);

        // even an empty file needs one packet so the worker knows the transfer happened
        if (n == 0 && meta.offset > 0) {
            break;
        }

        meta.chunk_len = (int)n;
        memcpy(packet, &meta, sizeof(meta));
        queue_packet(&w->out, MSG_SCHED_BINARY_CHUNK, packet, (int)(sizeof(meta) + n));

        // update the offset so the worker knows where this chunk belongs in the file
        meta.offset += (int)n;
        if (n == 0) {
            break;
        }
    }

    fclose(fp);
    return 0;
}

// send the checkpoint first, then the executable if needed, and finally the job assignment
void send_job_to_worker(struct job *j, struct worker *w)
{
    // refresh the file information in case the executable changed since submission
    update_file_info(j);

    // first send the saved checkpoint, if this is a resumed job (spec 14)
    int has_ckpt = (j->ckpt != NULL && j->ckpt_len > 0);
    if (has_ckpt) {
        // packet contains a small header followed by the actual checkpoint data
        int len = (int)sizeof(struct msg_ckpt_header) + j->ckpt_len;
        char *packet = malloc((size_t)len);
        if (packet != NULL) {
            struct msg_ckpt_header ch;
            ch.job_id = j->id;
            ch.data_len = j->ckpt_len;
            memcpy(packet, &ch, sizeof(ch));
            memcpy(packet + sizeof(ch), j->ckpt, (size_t)j->ckpt_len);
            queue_packet(&w->out, MSG_SCHED_CKPT_DATA, packet, len);
            free(packet);
        } else {
            // if allocation fails, the worker won't receive a checkpoint and starts from scratch
            has_ckpt = 0;
        }
    }

    // next send the executable, unless this worker already has the same version cached (spec 13)
    int file_sent = 0;
    if (j->ship_file) {
        if (worker_has_file(w, j->hash)) {
            // the hash identifies the exact version of the executable, so just tell the worker to use it
            struct msg_exec_cached ec;
            memset(&ec, 0, sizeof(ec));
            ec.job_id = j->id;
            strcpy(ec.exec_name, j->exec_name);
            strcpy(ec.hash, j->hash);
            queue_packet(&w->out, MSG_SCHED_EXEC_CACHED, &ec, sizeof(ec));
            file_sent = 1;
            log_line("[SCHEDULER] Job %d: %s already cached (sha1 %.8s...) on Worker %d, not sending",
                     j->id, j->binary, j->hash, w->id);
        } else if (send_file(w, j) == 0) {
            // this worker doesn't have the executable yet, so transfer it and update its cache
            worker_add_file(w, j->hash);
            file_sent = 1;
            log_line("[SCHEDULER] Job %d: sent %s (%d bytes, sha1 %.8s...) -> Worker %d",
                     j->id, j->binary, j->file_size, j->hash, w->id);
        }
    }

    // finally send the actual job assignment with its resources, arguments and executable details
    struct msg_assign_job a;
    memset(&a, 0, sizeof(a));
    a.job_id = j->id;
    a.cores = j->cores;
    a.ram_mb = j->ram_mb;
    a.gpu = j->gpu;
    a.time_limit = j->time_sec;
    a.file_sent = file_sent;
    a.has_checkpoint = has_ckpt;
    strcpy(a.binary, j->binary);
    strcpy(a.args, j->args);
    strcpy(a.exec_name, j->exec_name);
    strcpy(a.hash, j->hash);
    queue_packet(&w->out, MSG_SCHED_ASSIGN_JOB, &a, sizeof(a));
}

// move a job from QUEUED to RUNNING and update the worker's available resources
static void start_job(struct job *j, struct worker *w)
{
    // send the checkpoint, executable and assignment before marking the job as running
    send_job_to_worker(j, w);

    // record which worker is now responsible for this job
    j->state = JOB_RUNNING;
    j->worker_id = w->id;
    j->attempts++;
    j->avoid_worker = 0;

    // reserve the resources so the scheduler doesn't assign them to another job
    w->free_cores -= j->cores;
    w->free_ram_mb -= j->ram_mb;
    w->free_gpu -= j->gpu;
    w->running_jobs++;

    // jobs that were preempted to make room for this job can now be released
    release_held_jobs(j->id);

    // the priority 1 job has started, so its worker reservation is no longer needed
    if (w->reserved_for == j->id) {
        w->reserved_for = 0;
    }

    log_line("[SCHEDULER] Job %d QUEUED -> RUNNING on Worker %d (attempt %d)",
             j->id, w->id, j->attempts);

    // only mention the attempt number when this job is being retried
    if (j->attempts > 1) {
        notify_user(j->user, "[Event] Job %d (attempt %d) RUNNING on Worker %d.",
                    j->id, j->attempts, w->id);
    } else {
        notify_user(j->user, "[Event] Job %d RUNNING on Worker %d.", j->id, w->id);
    }
}

// check if job b should appear before job a in the scheduling queue
static int goes_before(const struct job *b, const struct job *a)
{
    // PRIORITY scheduling uses the effective priority, where smaller numbers mean higher priority
    if (sched.algo == ALGO_PRIORITY && b->eff_prio != a->eff_prio) {
        return b->eff_prio < a->eff_prio;
    }

    // for equal priorities or FIFO, older jobs go first (ids increase with submission time)
    return b->id < a->id;
}

// sort the queued jobs using the scheduling order above
static void sort_queue(struct job **list, int n)
{
    // selection sort is enough here because the queue has a fixed, relatively small size
    for (int a = 0; a < n; a++) {
        for (int b = a + 1; b < n; b++) {
            // move the job that should run first into the current position
            if (goes_before(list[b], list[a])) {
                struct job *tmp = list[a];
                list[a] = list[b];
                list[b] = tmp;
            }
        }
    }
}

// preempt just enough lower-priority jobs on one worker to make room for a priority 1 job (spec 10)
static void try_preemption(struct job *vip)
{
    // if a worker is already being cleared for this job, don't start preempting again
    for (int i = 0; i < MAX_WORKERS; i++) {
        struct worker *w = &sched.workers[i];
        if (w->used && w->state == WORKER_ALIVE && w->reserved_for == vip->id) {
            return;
        }
    }

    // look for a worker where stopping some jobs would make enough room
    for (int wi = 0; wi < MAX_WORKERS; wi++) {
        struct worker *w = &sched.workers[wi];
        if (!w->used || w->state != WORKER_ALIVE || w->fd < 0) {
            continue;
        }

        // don't interfere with a worker already reserved for another priority 1 job
        if (reserved_for_other(w, vip)) {
            continue;
        }

        // if the worker doesn't have enough total resources, preempting won't help
        if (w->total_cores < vip->cores || w->total_ram_mb < vip->ram_mb ||
            w->total_gpu < vip->gpu) {
            continue;
        }

        // collect jobs that are safe to preempt on this worker
        struct job *victims[MAX_WORKER_JOBS];
        int count = 0;
        for (int i = 0; i < MAX_JOBS && count < MAX_WORKER_JOBS; i++) {
            struct job *v = &sched.jobs[i];
            // don't preempt non-preemptible jobs, priority 1 jobs or jobs already being stopped
            if (v->used && v->state == JOB_RUNNING && v->worker_id == w->id &&
                v->preemptible && v->prio > 1 && !v->preempt_pending && !v->migrate_pending) {
                victims[count] = v;
                count++;
            }
        }

        // stop the lowest-priority jobs first (larger priority number means lower priority)
        // if priorities are equal, stop the newer job first
        for (int a = 0; a < count; a++) {
            for (int b = a + 1; b < count; b++) {
                int swap = 0;
                if (victims[b]->prio > victims[a]->prio) {
                    swap = 1;
                } else if (victims[b]->prio == victims[a]->prio &&
                           victims[b]->id > victims[a]->id) {
                    swap = 1;
                }

                if (swap) {
                    struct job *tmp = victims[a];
                    victims[a] = victims[b];
                    victims[b] = tmp;
                }
            }
        }

        // simulate freeing resources one victim at a time before actually stopping anything
        // this lets us stop only as many jobs as the priority 1 job needs
        int cores = w->free_cores;
        int ram = w->free_ram_mb;
        int gpu = w->free_gpu;
        int needed = 0;

        while (needed < count &&
               (cores < vip->cores || ram < vip->ram_mb || gpu < vip->gpu)) {
            cores += victims[needed]->cores;
            ram += victims[needed]->ram_mb;
            gpu += victims[needed]->gpu;
            needed++;
        }

        // even after stopping every eligible job, this worker still can't fit the new job
        if (cores < vip->cores || ram < vip->ram_mb || gpu < vip->gpu) {
            continue;
        }

        // reserve this worker so another priority 1 job doesn't try to use it at the same time
        w->reserved_for = vip->id;

        for (int k = 0; k < needed; k++) {
            struct job *v = victims[k];

            // remember which priority 1 job caused this preemption
            // held_for keeps the victim from being scheduled again too early
            v->preempt_pending = 1;
            v->held_for = vip->id;

            // ask the worker to stop the job; it will report OUTCOME_PREEMPTED afterwards
            struct msg_stop_job stop;
            stop.job_id = v->id;
            stop.reason = STOP_PREEMPT;
            queue_packet(&w->out, MSG_SCHED_STOP_JOB, &stop, sizeof(stop));

            log_line("[SCHEDULER] Preempting Job %d (prio %d) on Worker %d to make room for Priority 1 Job %d",
                     v->id, v->prio, w->id, vip->id);
        }
        return;
    }
}

// check whether another user's queued job should get a chance before this one because of quota
static struct job *quota_skip_for(struct job *j, struct job **list, int n)
{
    if (!over_quota(j->user)) {
        return NULL;
    }

    // find a queued job belonging to a different user who is still within their quota
    for (int k = 0; k < n; k++) {
        struct job *other = list[k];
        if (other->state == JOB_QUEUED && other->held_for == 0 &&
            strcmp(other->user, j->user) != 0 && !over_quota(other->user)) {
            return other;
        }
    }

    // if nobody else is waiting, let this user's job continue
    return NULL;
}

// perform one scheduling pass, following the order of scheduling decisions in the spec
void schedule_jobs(void)
{
    // static so this array doesn't need to be allocated on the stack every time
    static struct job *list[MAX_JOBS];
    int n = 0;
    time_t now = time(NULL);

    // collect queued jobs and calculate their effective priority
    for (int i = 0; i < MAX_JOBS; i++) {
        struct job *j = &sched.jobs[i];
        if (!j->used || j->state != JOB_QUEUED) {
            continue;
        }

        j->eff_prio = j->prio;
        if (sched.algo == ALGO_PRIORITY) {
            // aging prevents jobs from waiting forever just because higher-priority jobs keep arriving
            // every 10 seconds improves priority by 1, but priority can never go below 1
            int boost = (int)((now - j->queued_since) / 10);
            j->eff_prio = j->prio - boost;
            if (j->eff_prio < 1) {
                j->eff_prio = 1;
            }
        }

        list[n] = j;
        n++;
    }

    // no queued jobs means there is nothing to schedule
    if (n == 0) {
        return;
    }

    // sort jobs so we always consider them in the correct scheduling order
    sort_queue(list, n);

    for (int i = 0; i < n; i++) {
        struct job *j = list[i];

        // a preempted job must wait until the priority 1 job that displaced it has started
        if (j->held_for > 0) {
            struct job *vip = find_job(j->held_for);
            if (vip != NULL && (vip->state == JOB_QUEUED || vip->state == JOB_WAITING)) {
                continue;
            }

            // the priority 1 job started or no longer exists, so this job can be scheduled again
            j->held_for = 0;
        }

        // don't let a user who is over quota block other users who are still within their quota
        struct job *other = quota_skip_for(j, list, n);
        if (other != NULL) {
            // log only when the job is skipped in favour of a different job
            // this avoids printing the same message on every scheduling pass
            if (j->quota_logged_for != other->id) {
                log_line("[SCHEDULER] Skipping Job %d (user %s, quota exceeded) in favor of Job %d (user %s)",
                         j->id, j->user, other->id, other->user);
                j->quota_logged_for = other->id;
            }
            continue;
        }

        // find the best worker that has enough resources for this job
        // also keep the second-best one so we can explain why the first was chosen
        struct worker *best = NULL;
        struct worker *second = NULL;
        char why[128];

        for (int wi = 0; wi < MAX_WORKERS; wi++) {
            struct worker *w = &sched.workers[wi];

            // skip workers that are unavailable, reserved or don't have enough resources
            if (!worker_can_take(w, j) || reserved_for_other(w, j)) {
                continue;
            }

            // migrated jobs should preferably run on a different worker
            if (w->id == j->avoid_worker) {
                continue;
            }

            if (best == NULL) {
                // first worker that fits becomes the current best
                best = w;
            } else if (better_worker(w, best, j, why, sizeof(why))) {
                // found a better worker, so the previous best becomes second-best
                second = best;
                best = w;
            } else if (second == NULL || better_worker(w, second, j, why, sizeof(why))) {
                // this worker isn't the best, but it might still be the runner-up
                second = w;
            }
        }

        // if no other worker fits, allow the original worker as a fallback
        // this can happen when a migrated job couldn't find a different worker
        if (best == NULL && j->avoid_worker > 0) {
            struct worker *old = find_worker(j->avoid_worker);
            if (old != NULL && worker_can_take(old, j) && !reserved_for_other(old, j)) {
                best = old;
            }
        }

        if (best != NULL) {
            // log which worker was selected and why it was preferred over the next best option
            if (second != NULL) {
                better_worker(best, second, j, why, sizeof(why));
                log_line("[SCHEDULER] Job %d -> Worker %d (chosen over %d: %s)",
                         j->id, best->id, second->id, why);
            } else {
                log_line("[SCHEDULER] Job %d -> Worker %d (only worker that fits)", j->id, best->id);
            }

            start_job(j, best);
            continue;
        }

        // no available worker can fit the job, so priority 1 jobs can try preempting others
        if (j->prio == 1) {
            try_preemption(j);
        }

        // FIFO stops when the oldest job can't be scheduled, so later jobs cannot jump ahead
        // PRIORITY can continue checking smaller-priority jobs instead
        if (sched.algo == ALGO_FIFO) {
            break;
        }
    }
}
