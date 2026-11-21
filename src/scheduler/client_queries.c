#include "scheduler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// small helper so we don't have to write queue_text every time
static void reply(struct client *c, const char *text)
{
    queue_text(&c->out, MSG_SCHED_REPLY, text);
}

// nodes: show the status and available resources of every worker
void do_nodes(struct client *c)
{
    // static so the large buffer doesn't take up stack space on every call
    static char out[16384];
    out[0] = '\0';

    // print the table heading first
    append_text(out, sizeof(out), "--- Cluster Status ---\n");
    append_text(out, sizeof(out), "%-6s %-10s %-19s %-21s %-16s %s\n",
                "ID", "Status", "Cores (Free/Total)", "RAM (Free/Total)", "GPU (Free/Total)", "Jobs");

    int any = 0;
    for (int i = 0; i < MAX_WORKERS; i++) {
        struct worker *w = &sched.workers[i];
        if (!w->used) {
            continue;
        }
        any = 1;

        // build the resource strings separately so the columns stay aligned
        char cores[32];
        char ram[32];
        char gpu[32];
        snprintf(cores, sizeof(cores), "%d / %d", w->free_cores, w->total_cores);
        snprintf(ram, sizeof(ram), "%d / %d", w->free_ram_mb, w->total_ram_mb);
        snprintf(gpu, sizeof(gpu), "%d / %d", w->free_gpu, w->total_gpu);

        append_text(out, sizeof(out), "%-6d %-10s %-19s %-21s %-16s %d\n",
                    w->id, worker_state_name(w->state), cores, ram, gpu, w->running_jobs);
    }

    // handle the case where no workers have registered yet
    if (!any) {
        append_text(out, sizeof(out), "(no workers registered)\n");
    }
    append_text(out, sizeof(out), "----------------------");

    reply(c, out);
}

// status <id>: show the state, owner, worker and resource usage of a job
void do_status(struct client *c, int job_id)
{
    struct job *j = find_job(job_id);
    if (j == NULL) {
        char err[64];
        snprintf(err, sizeof(err), "[Client] Error: Job %d not found.", job_id);
        reply(c, err);
        return;
    }

    // build the complete response in one buffer
    char out[2048];
    out[0] = '\0';
    append_text(out, sizeof(out), "[Job %d] Status: %s\n", j->id, job_state_name(j->state));
    append_text(out, sizeof(out), "[Job %d] User: %s\n", j->id, j->user);

    if (j->state == JOB_RUNNING) {
        // these values are updated using the worker's latest heartbeat (spec 5D)
        append_text(out, sizeof(out), "  - Current RAM: %dMB / %dMB Limit\n", j->current_ram_mb, j->ram_mb);
        append_text(out, sizeof(out), "  - Page Faults: %d\n", j->page_faults);
        append_text(out, sizeof(out), "  - CPU Time: %.1fs\n", j->cpu_time);
        append_text(out, sizeof(out), "[Job %d] Assigned to: Worker %d", j->id, j->worker_id);
    } else {
        // for jobs that aren't running, show the last worker they were assigned to
        if (j->worker_id > 0) {
            append_text(out, sizeof(out), "[Job %d] Assigned to: Worker %d", j->id, j->worker_id);
        } else {
            append_text(out, sizeof(out), "[Job %d] Assigned to: None", j->id);
        }

        // finished jobs show their peak resource usage instead of current usage
        if (j->peak_ram_mb > 0 || j->state == JOB_COMPLETED || j->state == JOB_FAILED) {
            append_text(out, sizeof(out), "\n  - Peak RAM: %dMB / %dMB Limit", j->peak_ram_mb, j->ram_mb);
            append_text(out, sizeof(out), "\n  - Page Faults: %d", j->page_faults);
            append_text(out, sizeof(out), "\n  - CPU Time: %.1fs", j->cpu_time);
        }

        // show why the job failed or was cancelled, if a reason was recorded
        if (j->reason[0] != '\0') {
            append_text(out, sizeof(out), "\n  - Reason: %s", j->reason);
        }
    }

    // show the latest checkpoint so the user knows how much progress can be recovered (spec 14)
    if (j->ckpt_count > 0) {
        long age = (long)(time(NULL) - j->ckpt_time);
        append_text(out, sizeof(out), "\n  - Latest Checkpoint: #%d (%d bytes, age %lds)",
                    j->ckpt_count, j->ckpt_len, age);
    }

    reply(c, out);
}

// logs <id> [-f]: show saved output and optionally keep receiving new output
void do_logs(struct client *c, int job_id, int follow)
{
    struct job *j = find_job(job_id);
    if (j == NULL) {
        // logs uses LOG_EOF to tell the client when to stop waiting, even for errors
        char err[64];
        snprintf(err, sizeof(err), "[Client] Error: Job %d not found.", job_id);
        queue_text(&c->out, MSG_SCHED_LOG_EOF, err);
        return;
    }

    // send the output already saved for this job (up to 64 KB)
    if (j->log != NULL && j->log_len > 0) {
        queue_packet(&c->out, MSG_SCHED_LOG_CHUNK, j->log, j->log_len);
    }

    // without -f, the client only wants the existing output
    if (!follow) {
        queue_text(&c->out, MSG_SCHED_LOG_EOF, "");
        return;
    }

    log_line("[SCHEDULER] Client '%s' following Job %d logs", c->name, j->id);

    if (job_is_finished(j)) {
        // there won't be any more output, so end the stream immediately
        char footer[64];
        snprintf(footer, sizeof(footer), "-- Job %d finished --", j->id);
        queue_text(&c->out, MSG_SCHED_LOG_EOF, footer);
    } else {
        // remember which job this client is following
        // save_job_output() will send new output chunks to this client as they arrive
        c->follow_job = j->id;
    }
}

// cancel <id> (spec 5C)
void do_cancel(struct client *c, int job_id)
{
    char text[128];
    struct job *j = find_job(job_id);
    if (j == NULL) {
        snprintf(text, sizeof(text), "[Client] Error: Job %d not found.", job_id);
        reply(c, text);
        return;
    }

    // a job in a final state cannot be cancelled again
    if (job_is_finished(j)) {
        snprintf(text, sizeof(text), "[Client] Error: Job %d is already %s.", j->id, job_state_name(j->state));
        reply(c, text);
        return;
    }

    // save the old state because we need it for logging and notifications
    int old_state = j->state;

    if (old_state == JOB_RUNNING) {
        // the job is running on a worker, so ask it to kill the process
        struct worker *w = find_worker(j->worker_id);
        if (w != NULL) {
            if (w->fd >= 0) {
                struct msg_stop_job stop;
                stop.job_id = j->id;
                stop.reason = STOP_CANCEL;
                queue_packet(&w->out, MSG_SCHED_STOP_JOB, &stop, sizeof(stop));
            }

            // release the resources allocated to this job
            give_back_resources(w, j);
        }
        log_line("[SCHEDULER] Job %d RUNNING -> CANCELLED (kill sent, requested by %s)", j->id, c->name);
    } else {
        // QUEUED or WAITING jobs haven't started, so there is no worker to contact
        log_line("[SCHEDULER] Job %d %s -> CANCELLED (requested by %s)",
                 j->id, job_state_name(old_state), c->name);
    }

    // update the job state and clear any pending operations
    j->state = JOB_CANCELLED;
    j->preempt_pending = 0;
    j->migrate_pending = 0;
    j->current_ram_mb = 0;
    snprintf(j->reason, sizeof(j->reason), "Cancelled by %s", c->name);

    // release jobs that were waiting for this job to start and notify its owner
    release_held_jobs(j->id);
    notify_user(j->user, "[Event] Job %d %s -> CANCELLED (requested by %s).",
                j->id, job_state_name(old_state), c->name);
    end_log_followers(j->id);

    snprintf(text, sizeof(text), "[Client] Job %d cancelled.", j->id);
    reply(c, text);

    // jobs depending on this one may also need to be cancelled
    // then try scheduling again because resources may have become available
    check_dependencies();
    schedule_jobs();
}

// migrate <id>: stop a running job and put it back in the queue so it can run on another worker (spec 14)
void do_migrate(struct client *c, int job_id)
{
    char text[256];
    struct job *j = find_job(job_id);
    if (j == NULL) {
        snprintf(text, sizeof(text), "[Client] Error: Job %d does not exist.", job_id);
        reply(c, text);
        return;
    }

    // only running jobs have a worker to migrate away from
    if (j->state != JOB_RUNNING) {
        snprintf(text, sizeof(text), "[Client] Error: Job %d is not RUNNING (current state: %s).",
                 j->id, job_state_name(j->state));
        reply(c, text);
        return;
    }

    // don't start a second migration while the first one is still in progress
    if (j->migrate_pending) {
        snprintf(text, sizeof(text), "[Client] Error: Job %d is already being migrated.", j->id);
        reply(c, text);
        return;
    }

    struct worker *w = find_worker(j->worker_id);
    if (w == NULL || w->fd < 0) {
        reply(c, "[Client] Error: Worker running the job is unreachable.");
        return;
    }

    // ask the worker to stop the job
    // the scheduler puts it back in the queue after receiving OUTCOME_MIGRATED
    j->migrate_pending = 1;
    struct msg_stop_job stop;
    stop.job_id = j->id;
    stop.reason = STOP_MIGRATE;
    queue_packet(&w->out, MSG_SCHED_STOP_JOB, &stop, sizeof(stop));

    log_line("[SCHEDULER] Migrating Job %d off Worker %d (requested by %s)", j->id, w->id, c->name);

    // let the user know whether the job has a checkpoint to resume from
    if (j->ckpt_count > 0) {
        snprintf(text, sizeof(text), "[Client] Migrating Job %d off Worker %d. It will resume from checkpoint #%d.",
                 j->id, w->id, j->ckpt_count);
    } else {
        snprintf(text, sizeof(text), "[Client] Migrating Job %d off Worker %d.", j->id, w->id);
    }
    reply(c, text);
}

// crons: list all registered cron templates
void do_crons(struct client *c)
{
    // static because this buffer can get quite large with many templates
    static char out[65536];
    out[0] = '\0';

    // table headings
    append_text(out, sizeof(out), "--- Cron Templates ---\n");
    append_text(out, sizeof(out), "%-4s %-10s %-6s %-10s %-12s %s\n",
                "ID", "Interval", "Runs", "Status", "User", "Command");

    int any = 0;
    for (int i = 0; i < MAX_CRONS; i++) {
        struct cron *t = &sched.crons[i];
        if (!t->used) {
            continue;
        }
        any = 1;

        // convert the interval to a readable format like 30s
        char every[24];
        snprintf(every, sizeof(every), "%ds", t->every_sec);
        const char *status = "ACTIVE";
        if (!t->active) {
            status = "CANCELLED";
        }

        append_text(out, sizeof(out), "%-4d %-10s %-6d %-10s %-12s %s %s\n",
                    t->id, every, t->runs, status, t->user, t->binary, t->args);
    }

    // handle the case where no templates have been registered
    if (!any) {
        append_text(out, sizeof(out), "(no cron templates)\n");
    }
    append_text(out, sizeof(out), "----------------------");

    reply(c, out);
}

// cancel-cron <id>: stop future runs of a template without affecting jobs already created
void do_cancel_cron(struct client *c, int cron_id)
{
    char text[128];

    // find the template using its id
    struct cron *t = NULL;
    for (int i = 0; i < MAX_CRONS; i++) {
        if (sched.crons[i].used && sched.crons[i].id == cron_id) {
            t = &sched.crons[i];
        }
    }

    if (t == NULL) {
        snprintf(text, sizeof(text), "[Client] Error: Cron template %d does not exist.", cron_id);
        reply(c, text);
        return;
    }

    // don't cancel a template that has already been cancelled
    if (!t->active) {
        snprintf(text, sizeof(text), "[Client] Error: Cron template %d is already cancelled.", cron_id);
        reply(c, text);
        return;
    }

    // cron_tick() ignores inactive templates from now on
    // jobs created by previous runs are independent and will continue normally
    t->active = 0;
    log_line("[SCHEDULER] Cron %d cancelled by %s", cron_id, c->name);
    snprintf(text, sizeof(text), "[Client] Cron template %d cancelled (future runs stopped).", cron_id);
    reply(c, text);
}
