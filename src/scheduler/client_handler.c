#include "scheduler.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// a client sent its username, find a free slot and create its session
void login_client(int fd, const struct msg_client_login *login)
{
    // find an empty slot in the client table
    struct client *c = NULL;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (!sched.clients[i].used) {
            c = &sched.clients[i];
            break;
        }
    }

    // reject the connection if all client slots are occupied
    if (c == NULL) {
        log_line("[SCHEDULER] Too many clients, refusing a login");
        close(fd);
        return;
    }

    memset(c, 0, sizeof(*c));
    c->used = 1;
    c->fd = fd;

    // multiple clients can use the same username, they just share notifications
    snprintf(c->name, sizeof(c->name), "%s", login->username);

    // acknowledge the login so the client knows its connection was accepted
    queue_text(&c->out, MSG_CLIENT_LOGIN_ACK, "OK");
    log_line("[SCHEDULER] Client '%s' connected.", c->name);
}

// clean up a client when it closes its connection or breaks the protocol
void client_disconnected(struct client *c)
{
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }

    log_line("[SCHEDULER] Client '%s' disconnected.", c->name);

    // discard pending messages since there is nobody left to receive them
    free_outbox(&c->out);
    c->used = 0;
    c->follow_job = 0;
}

// add a job id to the dependency list, but don't add duplicates
static int add_dep(int *deps, int *count, int id, char *err, size_t err_size)
{
    // the same dependency might appear more than once in the input
    for (int i = 0; i < *count; i++) {
        if (deps[i] == id) {
            return 0;
        }
    }

    // don't allow the dependency array to exceed its fixed size
    if (*count >= MAX_DEPS) {
        snprintf(err, err_size, "[Client] Error: too many dependencies (max %d).", MAX_DEPS);
        return -1;
    }

    deps[*count] = id;
    (*count)++;
    return 0;
}

// check if a string contains only digits
static int all_digits(const char *s)
{
    // an empty string is not a valid number
    if (*s == '\0') {
        return 0;
    }

    for (int i = 0; s[i] != '\0'; i++) {
        // isdigit checks one character at a time
        if (!isdigit((unsigned char)s[i])) {
            return 0;
        }
    }
    return 1;
}

// convert something like "1,2,g3" into job ids (group dependencies are expanded at submission time)
static int read_deps(const char *text, int *deps, int *count, char *err, size_t err_size)
{
    *count = 0;

    // strtok_r modifies the string, so make a copy instead of changing the original request
    char copy[PATH_LEN];
    snprintf(copy, sizeof(copy), "%s", text);

    // split the input using commas, each token is either a job id or a group id
    char *save = NULL;
    for (char *tok = strtok_r(copy, ",", &save); tok != NULL; tok = strtok_r(NULL, ",", &save)) {
        // allow spaces after commas so inputs like "1, 2, 3" also work
        while (*tok == ' ') {
            tok++;
        }

        if (*tok == '\0') {
            continue;
        }

        if (tok[0] == 'g') {
            // a token starting with g refers to a group, for example g3 means all jobs in group 3
            if (!all_digits(tok + 1) || atoi(tok + 1) <= 0) {
                snprintf(err, err_size, "[Client] Error: invalid group dependency '%s'.", tok);
                return -1;
            }

            int group = atoi(tok + 1);
            int found = 0;

            // expand the group into individual job ids
            // this means the dependency list stores actual job ids, not group ids
            for (int i = 0; i < MAX_JOBS; i++) {
                struct job *j = &sched.jobs[i];
                if (j->used && j->group_id == group) {
                    if (add_dep(deps, count, j->id, err, err_size) < 0) {
                        return -1;
                    }
                    found++;
                }
            }

            // reject the request if the group has no jobs when the dependency is submitted
            if (found == 0) {
                snprintf(err, err_size, "[Client] Error: group 'g%d' does not exist at submit time.", group);
                return -1;
            }
        } else {
            // otherwise this token should be a normal job id
            if (!all_digits(tok)) {
                snprintf(err, err_size, "[Client] Error: invalid dependency token '%s'.", tok);
                return -1;
            }

            int id = atoi(tok);

            // dependencies must refer to jobs that already exist
            if (find_job(id) == NULL) {
                snprintf(err, err_size, "[Client] Error: dependency Job %d does not exist.", id);
                return -1;
            }

            if (add_dep(deps, count, id, err, err_size) < 0) {
                return -1;
            }
        }
    }
    return 0;
}

// get an unused cron slot, or reuse an inactive template if the table is full
static struct cron *free_cron_slot(void)
{
    // prefer a completely unused slot
    for (int i = 0; i < MAX_CRONS; i++) {
        if (!sched.crons[i].used) {
            return &sched.crons[i];
        }
    }

    // if every slot has been used, cancelled templates can be reused
    for (int i = 0; i < MAX_CRONS; i++) {
        if (!sched.crons[i].active) {
            return &sched.crons[i];
        }
    }

    // all templates are active, so there is no room for another one
    return NULL;
}

// handle submissions with -every by creating a cron template instead of a normal job (spec 12)
static void add_cron(struct client *c, const struct msg_submit_req *req)
{
    // cron templates cannot have dependencies according to the spec
    if (req->depends_on[0] != '\0') {
        queue_text(&c->out, MSG_SCHED_REPLY, "[Client] Error: cannot combine -every with -depends-on.");
        return;
    }

    struct cron *t = free_cron_slot();
    if (t == NULL) {
        queue_text(&c->out, MSG_SCHED_REPLY, "[Client] Error: maximum cron templates reached.");
        return;
    }

    // store the original submit options so every cron run can create a fresh job from them
    // cron ids have their own counter, separate from normal job ids
    memset(t, 0, sizeof(*t));
    t->used = 1;
    t->id = sched.next_cron_id;
    sched.next_cron_id++;
    t->active = 1;
    strcpy(t->user, c->name);
    strcpy(t->binary, req->binary);
    strcpy(t->args, req->args);
    t->cores = req->cores;
    t->ram_mb = req->ram_mb;
    t->gpu = req->gpu;
    t->time_sec = req->time_sec;
    t->prio = req->prio;
    t->group_id = req->group_id;
    t->preemptible = req->preemptible;
    t->every_sec = req->every_sec;

    // make the first run due immediately instead of waiting for one full interval
    t->next_due = time(NULL);

    log_line("[SCHEDULER] Cron template %d SUBMITTED by %s (every %ds)", t->id, c->name, t->every_sec);

    char reply[128];
    snprintf(reply, sizeof(reply),
             "[Client] Cron template registered (every %ds).\n[Client] Template ID assigned: %d",
             t->every_sec, t->id);
    queue_text(&c->out, MSG_SCHED_REPLY, reply);

    // create the first job from the template and immediately try to schedule it
    cron_tick();
    schedule_jobs();
}

// handle a normal job submission
static void do_submit(struct client *c, struct msg_submit_req *req)
{
    // make sure all strings are null-terminated before using them
    // never assume data received over the network is already valid
    req->binary[PATH_LEN - 1] = '\0';
    req->args[PATH_LEN - 1] = '\0';
    req->depends_on[PATH_LEN - 1] = '\0';

    // validate resource requirements and priority again on the server
    // client-side checks alone aren't enough because requests can be sent directly
    if (req->cores <= 0 || req->ram_mb <= 0 || req->time_sec <= 0 ||
        req->prio < 1 || req->prio > 3 || req->gpu < 0 || req->binary[0] == '\0') {
        queue_text(&c->out, MSG_SCHED_REPLY, "[Client] Error: invalid submit resource/priority flags.");
        return;
    }

    // requests with -every are handled as cron templates, not normal jobs
    if (req->every_sec > 0) {
        add_cron(c, req);
        return;
    }

    // parse the dependency string into an array of job ids
    // if any token is invalid, read_deps fills in the error message
    int deps[MAX_DEPS];
    int num_deps = 0;
    char err[256];
    if (read_deps(req->depends_on, deps, &num_deps, err, sizeof(err)) < 0) {
        queue_text(&c->out, MSG_SCHED_REPLY, err);
        return;
    }

    // enforce the queue limit before creating the job (spec 4A)
    if (count_queued() >= MAX_QUEUE_LEN) {
        log_line("[SCHEDULER] Rejecting submit from %s: QUEUE_FULL", c->name);
        queue_text(&c->out, MSG_SCHED_REPLY, "[Client] QUEUE_FULL: The job queue is full (1024 entries).");
        return;
    }

    // create the job, this can fail if every slot is occupied by an unfinished job
    struct job *j = new_job(c->name, req, deps, num_deps, 0);
    if (j == NULL) {
        log_line("[SCHEDULER] Rejecting submit from %s: QUEUE_FULL (job table full)", c->name);
        queue_text(&c->out, MSG_SCHED_REPLY, "[Client] QUEUE_FULL: Too many unfinished jobs.");
        return;
    }

    log_line("[SCHEDULER] Job %d SUBMITTED by %s", j->id, c->name);

    // send back the assigned job id and mention if it has to wait for dependencies
    char reply[512];
    if (num_deps > 0) {
        snprintf(reply, sizeof(reply), "[Client] Job submitted (WAITING on %s).\n[Client] Job ID assigned: %d",
                 req->depends_on, j->id);
    } else {
        snprintf(reply, sizeof(reply), "[Client] Job submitted.\n[Client] Job ID assigned: %d", j->id);
    }
    queue_text(&c->out, MSG_SCHED_REPLY, reply);

    // some or all dependencies might already be completed, so check before scheduling
    check_dependencies();
    schedule_jobs();
}

// receive a message from a client and pass it to the correct handler
void handle_client_message(struct client *c, const struct packet_header *hdr)
{
    int fd = c->fd;
    int id = 0;

    if (hdr->type == MSG_CLIENT_NODES_REQ) {
        // this request has no body, so skip any extra bytes before handling it
        if (skip_bytes(fd, hdr->length) < 0) {
            client_disconnected(c);
            return;
        }
        do_nodes(c);

    } else if (hdr->type == MSG_CLIENT_CRONS_REQ) {
        if (skip_bytes(fd, hdr->length) < 0) {
            client_disconnected(c);
            return;
        }
        do_crons(c);

    } else if (hdr->type == MSG_CLIENT_LOGS_UNSUB) {
        // Ctrl+C during logs -f stops the live output stream for this client
        if (skip_bytes(fd, hdr->length) < 0) {
            client_disconnected(c);
            return;
        }
        c->follow_job = 0;

    } else if (hdr->type == MSG_CLIENT_SUBMIT_REQ) {
        // submit requests contain the full set of job options, so read the request structure
        struct msg_submit_req req;
        if (read_body(fd, hdr, &req, sizeof(req)) < 0) {
            client_disconnected(c);
            return;
        }
        do_submit(c, &req);

    } else if (hdr->type == MSG_CLIENT_LOGS_REQ) {
        struct msg_logs_req req;
        if (read_body(fd, hdr, &req, sizeof(req)) < 0) {
            client_disconnected(c);
            return;
        }
        do_logs(c, req.job_id, req.follow);

    } else if (hdr->type == MSG_CLIENT_STATUS_REQ || hdr->type == MSG_CLIENT_CANCEL_REQ ||
               hdr->type == MSG_CLIENT_MIGRATE_REQ || hdr->type == MSG_CLIENT_CANCEL_CRON) {
        // these four requests all carry just one integer id, so they can share the same read
        if (read_body(fd, hdr, &id, sizeof(id)) < 0) {
            client_disconnected(c);
            return;
        }

        // after reading the id, call the handler based on the message type
        if (hdr->type == MSG_CLIENT_STATUS_REQ) {
            do_status(c, id);
        } else if (hdr->type == MSG_CLIENT_CANCEL_REQ) {
            do_cancel(c, id);
        } else if (hdr->type == MSG_CLIENT_MIGRATE_REQ) {
            do_migrate(c, id);
        } else {
            do_cancel_cron(c, id);
        }

    } else if (skip_bytes(fd, hdr->length) < 0) {
        // unknown message type, skip its body so the next read starts at the next header
        // if skipping fails, the connection is no longer safe to use
        client_disconnected(c);
    }
}
