// everything about workers on the scheduler side: registering, heartbeats, dead worker rescue and their messages
#include "scheduler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// look up a worker by its id, NULL if we don't know it
struct worker *find_worker(int id)
{
    for (int i = 0; i < MAX_WORKERS; i++) {
        if (sched.workers[i].used && sched.workers[i].id == id) {
            return &sched.workers[i];
        }
    }
    return NULL;
}

// does this worker already have the program with this hash
int worker_has_file(const struct worker *w, const char *hash)
{
    // empty hash means the program is never shipped, so never cached
    if (hash[0] == '\0') {
        return 0;
    }
    for (int i = 0; i < w->num_cached; i++) {
        if (strcmp(w->cached[i], hash) == 0) {
            return 1;
        }
    }
    return 0;
}

// remember that this worker now has the program
void worker_add_file(struct worker *w, const char *hash)
{
    // nothing to add, or we already know
    if (hash[0] == '\0' || worker_has_file(w, hash)) {
        return;
    }
    // add to the end of the list if there is space
    if (w->num_cached < MAX_CACHED_FILES) {
        strcpy(w->cached[w->num_cached], hash);
        w->num_cached++;
    }
}

// the worker no longer has this program (cache miss)
void worker_forget_file(struct worker *w, const char *hash)
{
    for (int i = 0; i < w->num_cached; i++) {
        if (strcmp(w->cached[i], hash) == 0) {
            // move the last one into this spot
            strcpy(w->cached[i], w->cached[w->num_cached - 1]);
            w->num_cached--;
            return;
        }
    }
}

// a job left this worker, so its cores, ram and gpus are free again
void give_back_resources(struct worker *w, const struct job *j)
{
    w->free_cores += j->cores;
    w->free_ram_mb += j->ram_mb;
    w->free_gpu += j->gpu;
    if (w->running_jobs > 0) {
        w->running_jobs--;
    }
}

// find a slot for a new worker, reuse a dead one if the table is full
static struct worker *free_worker_slot(void)
{
    // first choice: a slot that was never used
    for (int i = 0; i < MAX_WORKERS; i++) {
        if (!sched.workers[i].used) {
            return &sched.workers[i];
        }
    }
    // second choice: a dead worker, its jobs were already rescued
    for (int i = 0; i < MAX_WORKERS; i++) {
        if (sched.workers[i].state == WORKER_DEAD) {
            log_line("[SCHEDULER] Worker table full, reusing slot of dead Worker %d",
                     sched.workers[i].id);
            return &sched.workers[i];
        }
    }
    // every slot holds a live worker
    return NULL;
}

// a new worker said hello, give it an id
void register_worker(int fd, const struct msg_worker_register *reg)
{
    struct worker *w = free_worker_slot();
    if (w == NULL) {
        log_line("[SCHEDULER] Worker table full (%d), refusing new worker", MAX_WORKERS);
        close(fd);
        return;
    }

    // wipe whatever an old dead worker left in this slot
    free_outbox(&w->out);
    memset(w, 0, sizeof(*w));

    // fill in the new worker, everything starts free
    w->used = 1;
    w->id = sched.next_worker_id;
    sched.next_worker_id++;
    w->fd = fd;
    w->state = WORKER_ALIVE;
    w->last_heartbeat = time(NULL);
    w->total_cores = reg->cores;
    w->free_cores = reg->cores;
    w->total_ram_mb = reg->ram_mb;
    w->free_ram_mb = reg->ram_mb;
    w->total_gpu = reg->gpu;
    w->free_gpu = reg->gpu;

    // tell the worker its id
    struct msg_worker_reg_ack ack;
    ack.worker_id = w->id;
    queue_packet(&w->out, MSG_WORKER_REG_ACK, &ack, sizeof(ack));

    log_line("[SCHEDULER] Worker %d connected. Cores: %d, RAM: %dMB, GPU: %d",
             w->id, w->total_cores, w->total_ram_mb, w->total_gpu);

    // a new worker might fit jobs that were stuck
    schedule_jobs();
}

// the tcp connection closed, heartbeats will now time out and mark it dead
void worker_disconnected(struct worker *w)
{
    if (w->fd >= 0) {
        close(w->fd);
        w->fd = -1;
    }
    free_outbox(&w->out);

    // a drained worker leaving is normal, nothing to rescue (spec 9)
    if (w->state == WORKER_DRAINING && w->running_jobs == 0) {
        log_line("[SCHEDULER] Worker %d DRAINING -> gone (drain complete, disconnected)", w->id);
        w->used = 0;
        return;
    }

    // otherwise we let check_heartbeats() take it through SUSPECTED and DEAD
    log_line("[SCHEDULER] Worker %d connection lost, waiting for heartbeat timeout", w->id);
}

// worker is gone, move its running jobs back to the queue (spec 4C)
static void mark_dead(struct worker *w)
{
    if (w->fd >= 0) {
        close(w->fd);
        w->fd = -1;
    }
    free_outbox(&w->out);

    // a dead worker offers nothing
    log_line("[SCHEDULER] Worker %d -> DEAD (3 missed heartbeats)", w->id);
    w->state = WORKER_DEAD;
    w->free_cores = 0;
    w->free_ram_mb = 0;
    w->free_gpu = 0;
    w->running_jobs = 0;

    // rescue every job that was running there
    for (int i = 0; i < MAX_JOBS; i++) {
        struct job *j = &sched.jobs[i];
        if (!j->used || j->state != JOB_RUNNING || j->worker_id != w->id) {
            continue;
        }

        // RUNNING -> LOST first, then we decide where it goes
        notify_user(j->user, "[Event] WARNING: Worker %d DEAD.", w->id);
        j->state = JOB_LOST;
        j->preempt_pending = 0;
        j->migrate_pending = 0;
        j->current_ram_mb = 0;

        if (j->attempts >= MAX_ATTEMPTS) {
            // out of tries
            j->state = JOB_FAILED_PERMANENT;
            snprintf(j->reason, sizeof(j->reason),
                     "Exceeded retry limit (%d attempts) after Worker %d died.",
                     MAX_ATTEMPTS, w->id);
            log_line("[SCHEDULER] Job %d RUNNING -> LOST -> FAILED_PERMANENT", j->id);
            notify_user(j->user, "[Event] Job %d FAILED_PERMANENT (exceeded %d attempts).",
                        j->id, MAX_ATTEMPTS);
            // anyone running logs -f on it should stop waiting
            end_log_followers(j->id);
            // jobs we preempted for it can run again
            release_held_jobs(j->id);
        } else {
            // try again somewhere else
            j->state = JOB_QUEUED;
            j->worker_id = 0;
            j->queued_since = time(NULL);
            log_line("[SCHEDULER] Job %d RUNNING -> LOST -> QUEUED", j->id);
            notify_user(j->user, "[Event] Job %d (attempt %d) moved back to QUEUED.",
                        j->id, j->attempts);
        }
    }

    // a permanent failure can cancel waiting jobs, then start whatever we can
    check_dependencies();
    schedule_jobs();
}

// tell owners of jobs on this worker that it looks unwell
static void warn_suspected(struct worker *w)
{
    for (int i = 0; i < MAX_JOBS; i++) {
        struct job *j = &sched.jobs[i];
        if (j->used && j->state == JOB_RUNNING && j->worker_id == w->id) {
            notify_user(j->user, "[Event] WARNING: Worker %d SUSPECTED (missed heartbeat).", w->id);
        }
    }
}

// called every second, moves quiet workers to SUSPECTED and then DEAD
void check_heartbeats(void)
{
    time_t now = time(NULL);

    for (int i = 0; i < MAX_WORKERS; i++) {
        struct worker *w = &sched.workers[i];
        // empty slots and already dead workers have nothing to check
        if (!w->used || w->state == WORKER_DEAD) {
            continue;
        }

        // a heartbeat is sitting in the socket, we just haven't read it yet
        if (w->fd >= 0 && socket_has_data(w->fd)) {
            continue;
        }

        // how long since we last heard from it
        long quiet = (long)(now - w->last_heartbeat);
        if (quiet >= DEAD_AFTER_SEC) {
            // 3 missed heartbeats
            mark_dead(w);
        } else if (quiet >= SUSPECT_AFTER_SEC && w->state == WORKER_ALIVE) {
            // 1 missed heartbeat, stop giving it jobs for now
            w->state = WORKER_SUSPECTED;
            log_line("[SCHEDULER] Worker %d ALIVE -> SUSPECTED (missed heartbeat)", w->id);
            warn_suspected(w);
        }
    }
}

// the worker told us which programs it has in its cache folder
static void on_cache_list(struct worker *w, const struct packet_header *hdr)
{
    struct msg_worker_cache_list list;
    if (read_body(w->fd, hdr, &list, sizeof(list)) < 0) {
        worker_disconnected(w);
        return;
    }

    // replace what we knew with the fresh list
    w->num_cached = 0;
    for (int i = 0; i < list.count && i < MAX_CACHED_FILES; i++) {
        // make sure each hash string ends before using it
        list.hashes[i][HASH_LEN - 1] = '\0';
        worker_add_file(w, list.hashes[i]);
    }
}

// worker is alive, update its load and its jobs' live numbers
static void on_heartbeat(struct worker *w, const struct packet_header *hdr)
{
    struct msg_worker_heartbeat hb;
    if (read_body(w->fd, hdr, &hb, sizeof(hb)) < 0) {
        worker_disconnected(w);
        return;
    }

    w->last_heartbeat = time(NULL);
    w->cpu_load = hb.cpu_load;

    // a heartbeat after a missed one brings it straight back (a draining worker stays draining)
    if (w->state == WORKER_SUSPECTED) {
        w->state = WORKER_ALIVE;
        log_line("[SCHEDULER] Worker %d SUSPECTED -> ALIVE (heartbeat received)", w->id);
    }

    // copy the live numbers for each job (spec 5D)
    for (int i = 0; i < hb.num_jobs && i < MAX_WORKER_JOBS; i++) {
        struct job *j = find_job(hb.jobs[i].job_id);
        // skip jobs we already consider finished or moved
        if (j == NULL || j->state != JOB_RUNNING) {
            continue;
        }
        j->current_ram_mb = hb.jobs[i].current_ram_mb;
        if (hb.jobs[i].peak_ram_mb > j->peak_ram_mb) {
            j->peak_ram_mb = hb.jobs[i].peak_ram_mb;
        }
        j->page_faults = hb.jobs[i].page_faults;
        j->cpu_time = hb.jobs[i].cpu_time;
    }

    // a heartbeat is one of the moments we try to schedule (spec 4A)
    schedule_jobs();
}

// worker typed drain or got Ctrl+C, no new jobs for it (spec 9)
static void on_drain(struct worker *w, const struct packet_header *hdr)
{
    // the message has no useful body, throw away whatever came with it
    if (skip_bytes(w->fd, hdr->length) < 0) {
        worker_disconnected(w);
        return;
    }
    if (w->state != WORKER_DRAINING) {
        log_line("[SCHEDULER] Worker %d %s -> DRAINING", w->id, worker_state_name(w->state));
        w->state = WORKER_DRAINING;
    }
}

// the worker lost the cached program, send the whole file again
static void on_cache_miss(struct worker *w, const struct packet_header *hdr)
{
    struct msg_cache_miss miss;
    if (read_body(w->fd, hdr, &miss, sizeof(miss)) < 0) {
        worker_disconnected(w);
        return;
    }
    miss.hash[HASH_LEN - 1] = '\0';

    log_line("[SCHEDULER] Worker %d reported cache miss for Job %d (sha1 %.8s...), resending file",
             w->id, miss.job_id, miss.hash);
    // we were wrong about it having the file
    worker_forget_file(w, miss.hash);

    // the job keeps its worker and attempt count, this isn't a failure
    struct job *j = find_job(miss.job_id);
    if (j != NULL && j->state == JOB_RUNNING && j->worker_id == w->id) {
        // worker_has_file is now false, so this sends the full file
        send_job_to_worker(j, w);
    }
}

// some new output from a running job
static void on_job_output(struct worker *w, const struct packet_header *hdr)
{
    // body is a small header followed by the text
    char *body = read_body_alloc(w->fd, hdr);
    if (body == NULL || hdr->length < (int)sizeof(struct msg_job_output_hdr)) {
        free(body);
        worker_disconnected(w);
        return;
    }

    struct msg_job_output_hdr out;
    memcpy(&out, body, sizeof(out));
    int text_len = hdr->length - (int)sizeof(out);

    // keep it for logs and pass it to anyone following
    struct job *j = find_job(out.job_id);
    if (j != NULL) {
        save_job_output(j, body + sizeof(out), text_len);
    }
    free(body);
}

// the job wrote a new checkpoint, keep the latest one (spec 14)
static void on_checkpoint(struct worker *w, const struct packet_header *hdr)
{
    // body is a small header followed by the checkpoint bytes
    char *body = read_body_alloc(w->fd, hdr);
    if (body == NULL || hdr->length < (int)sizeof(struct msg_ckpt_header)) {
        free(body);
        worker_disconnected(w);
        return;
    }

    struct msg_ckpt_header ch;
    memcpy(&ch, body, sizeof(ch));
    int data_len = hdr->length - (int)sizeof(ch);

    struct job *j = find_job(ch.job_id);
    if (j == NULL) {
        free(body);
        return;
    }

    // slide the data to the front of the buffer and keep the buffer
    memmove(body, body + sizeof(ch), (size_t)data_len);
    // only the newest checkpoint matters, drop the old one
    free(j->ckpt);
    j->ckpt = body;
    j->ckpt_len = data_len;
    j->ckpt_count++;
    j->ckpt_time = time(NULL);
    log_line("[SCHEDULER] Job %d saved checkpoint #%d (%d bytes)", j->id, j->ckpt_count, data_len);
}

// put a job back in the queue after preemption or migration, this doesn't use up an attempt
static void requeue_without_attempt(struct job *j)
{
    j->state = JOB_QUEUED;
    j->worker_id = 0;
    j->queued_since = time(NULL);
    j->current_ram_mb = 0;
    // starting it bumped attempts, undo that because this wasn't a failure
    if (j->attempts > 0) {
        j->attempts--;
    }
}

// a job finished on the worker, one way or another
static void on_job_done(struct worker *w, const struct packet_header *hdr)
{
    struct msg_job_done done;
    if (read_body(w->fd, hdr, &done, sizeof(done)) < 0) {
        worker_disconnected(w);
        return;
    }
    done.reason[TEXT_LEN - 1] = '\0';

    // ignore jobs we already moved on from, like ones the user cancelled
    struct job *j = find_job(done.job_id);
    if (j == NULL || j->state != JOB_RUNNING || j->worker_id != w->id) {
        return;
    }

    // the job no longer uses this worker
    give_back_resources(w, j);
    j->current_ram_mb = 0;
    if (done.peak_ram_mb > j->peak_ram_mb) {
        j->peak_ram_mb = done.peak_ram_mb;
    }
    j->page_faults = done.page_faults;
    j->cpu_time = done.cpu_time;

    if (done.outcome == OUTCOME_COMPLETED) {
        // exit code 0
        j->state = JOB_COMPLETED;
        j->preempt_pending = 0;
        j->migrate_pending = 0;
        strcpy(j->reason, "Completed (exit code 0)");
        log_line("[SCHEDULER] Job %d RUNNING -> COMPLETED on Worker %d", j->id, w->id);
        notify_user(j->user, "[Event] Job %d COMPLETED successfully.", j->id);
        end_log_followers(j->id);
    } else if (done.outcome == OUTCOME_PREEMPTED) {
        // we killed it for a priority 1 job, back in line (spec 10)
        requeue_without_attempt(j);
        j->preempt_pending = 0;
        log_line("[SCHEDULER] Job %d RUNNING -> QUEUED (preempted on Worker %d)", j->id, w->id);
        notify_user(j->user, "[Event] Job %d preempted on Worker %d and moved back to QUEUED.",
                    j->id, w->id);
    } else if (done.outcome == OUTCOME_MIGRATED) {
        // the user asked to move it, back in line but not on this worker (spec 14)
        requeue_without_attempt(j);
        j->migrate_pending = 0;
        j->avoid_worker = w->id;
        log_line("[SCHEDULER] Job %d RUNNING -> QUEUED (migrated off Worker %d, checkpoint #%d)",
                 j->id, w->id, j->ckpt_count);
        if (j->ckpt_count > 0) {
            notify_user(j->user,
                        "[Event] Job %d stopped on Worker %d and moved back to QUEUED; it resumes from checkpoint #%d.",
                        j->id, w->id, j->ckpt_count);
        } else {
            notify_user(j->user, "[Event] Job %d stopped on Worker %d and moved back to QUEUED.",
                        j->id, w->id);
        }
    } else {
        // crash, non-zero exit, timeout or memory limit
        j->state = JOB_FAILED;
        j->preempt_pending = 0;
        j->migrate_pending = 0;
        snprintf(j->reason, sizeof(j->reason), "%s", done.reason);
        log_line("[SCHEDULER] Job %d RUNNING -> FAILED on Worker %d. Reason: %s",
                 j->id, w->id, j->reason);
        notify_user(j->user, "[Event] Job %d FAILED. Reason: %s", j->id, j->reason);
        end_log_followers(j->id);
        release_held_jobs(j->id);
    }

    // dependents may move on now, and the freed resources can start something
    check_dependencies();
    schedule_jobs();
}

// one message came in from a worker, hand it to the right function
void handle_worker_message(struct worker *w, const struct packet_header *hdr)
{
    if (hdr->type == MSG_WORKER_CACHE_LIST) {
        on_cache_list(w, hdr);
    } else if (hdr->type == MSG_WORKER_HEARTBEAT) {
        on_heartbeat(w, hdr);
    } else if (hdr->type == MSG_WORKER_DRAIN) {
        on_drain(w, hdr);
    } else if (hdr->type == MSG_WORKER_CACHE_MISS) {
        on_cache_miss(w, hdr);
    } else if (hdr->type == MSG_WORKER_JOB_OUTPUT) {
        on_job_output(w, hdr);
    } else if (hdr->type == MSG_WORKER_CHECKPOINT) {
        on_checkpoint(w, hdr);
    } else if (hdr->type == MSG_WORKER_JOB_DONE) {
        on_job_done(w, hdr);
    } else if (skip_bytes(w->fd, hdr->length) < 0) {
        // unknown message: skip its body so the next header lines up
        worker_disconnected(w);
    }
}
