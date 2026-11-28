#include "worker.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

// mac needs this for proc_pidinfo
#ifdef __APPLE__
#include <libproc.h>
#endif

// read how much ram, page faults and cpu time a running process is using (spec 5D)
static void read_usage(pid_t pid, int *ram_mb, int *faults, double *cpu)
{
    // start from zero in case we can't read anything
    *ram_mb = 0;
    *faults = 0;
    *cpu = 0.0;

#ifdef __APPLE__
    // mac: one call gives us everything
    struct proc_taskinfo info;
    if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &info, sizeof(info)) == (int)sizeof(info)) {
        *ram_mb = (int)(info.pti_resident_size / (1024 * 1024));
        *faults = (int)info.pti_faults;
        // cpu times are in nanoseconds
        *cpu = (double)(info.pti_total_user + info.pti_total_system) / 1e9;
    }
#else
    char path[64];

    // linux: second number in statm is resident pages
    snprintf(path, sizeof(path), "/proc/%d/statm", (int)pid);
    FILE *fp = fopen(path, "r");
    if (fp != NULL) {
        unsigned long size_pages = 0;
        unsigned long resident_pages = 0;
        if (fscanf(fp, "%lu %lu", &size_pages, &resident_pages) == 2) {
            // pages times page size, then bytes to MB
            long page = sysconf(_SC_PAGESIZE);
            *ram_mb = (int)((unsigned long long)resident_pages * (unsigned long long)page / (1024 * 1024));
        }
        fclose(fp);
    }

    // stat has faults and cpu ticks, skip past the ")" because the name can have spaces
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    fp = fopen(path, "r");
    if (fp != NULL) {
        char line[1024];
        if (fgets(line, sizeof(line), fp) != NULL) {
            char *after_name = strrchr(line, ')');
            unsigned long minflt = 0, cminflt = 0, majflt = 0, cmajflt = 0, utime = 0, stime = 0;
            // skip state and 6 more fields, then read faults and user/system cpu ticks
            if (after_name != NULL &&
                sscanf(after_name + 2, "%*c %*d %*d %*d %*d %*d %*u %lu %lu %lu %lu %lu %lu",
                       &minflt, &cminflt, &majflt, &cmajflt, &utime, &stime) == 6) {
                *faults = (int)(minflt + majflt);
                // ticks to seconds
                *cpu = (double)(utime + stime) / (double)sysconf(_SC_CLK_TCK);
            }
        }
        fclose(fp);
    }
#endif
}

// send anything new in output.log to the scheduler (spec 5B)
static void send_new_output(struct running_job *job)
{
    if (job->log_fd < 0) {
        return;
    }

    // one buffer: small header at the front, text right after it
    char packet[sizeof(struct msg_job_output_hdr) + 4096];
    char *text = packet + sizeof(struct msg_job_output_hdr);

    // read keeps going from where it stopped last time, so we only get new text
    ssize_t n;
    while ((n = read(job->log_fd, text, 4096)) > 0) {
        struct msg_job_output_hdr hdr;
        hdr.job_id = job->job_id;
        hdr.text_len = (int)n;
        memcpy(packet, &hdr, sizeof(hdr));
        send_packet(me.fd, MSG_WORKER_JOB_OUTPUT, packet, (int)(sizeof(hdr) + n));
    }
}

// name of a common signal in plain words
static const char *signal_words(int sig)
{
    if (sig == SIGSEGV) return "SIGSEGV - Segmentation Fault";
    if (sig == SIGFPE) return "SIGFPE - Floating Point Exception";
    if (sig == SIGABRT) return "SIGABRT - Aborted";
    if (sig == SIGBUS) return "SIGBUS - Bus Error";
    if (sig == SIGILL) return "SIGILL - Illegal Instruction";
    if (sig == SIGKILL) return "SIGKILL - Killed";
    if (sig == SIGTERM) return "SIGTERM - Terminated";
    if (sig == SIGXFSZ) return "SIGXFSZ - Output File Too Large";
    return NULL;
}

// work out why the job ended and say it in plain words (spec 5E)
static void explain_exit(const struct running_job *job, int status, struct msg_job_done *done)
{
    // if we killed it ourselves we already know why
    if (job->kill_reason == KILL_CANCEL) {
        done->outcome = OUTCOME_CANCELLED;
        strcpy(done->reason, "Cancelled by user.");
        return;
    }
    if (job->kill_reason == KILL_PREEMPT) {
        done->outcome = OUTCOME_PREEMPTED;
        strcpy(done->reason, "Preempted for higher-priority job.");
        return;
    }
    if (job->kill_reason == KILL_MIGRATE) {
        done->outcome = OUTCOME_MIGRATED;
        strcpy(done->reason, "Migrated to another worker.");
        return;
    }

    // everything below is a failure unless it exited with 0
    done->outcome = OUTCOME_FAILED;

    if (job->kill_reason == KILL_TIMEOUT) {
        snprintf(done->reason, sizeof(done->reason), "Wall-clock timeout exceeded (%ds limit).", job->time_limit);
        return;
    }
    if (job->kill_reason == KILL_MEMORY) {
        snprintf(done->reason, sizeof(done->reason), "Memory limit exceeded (%dMB limit).", job->ram_mb);
        return;
    }

    // killed by a signal it didn't catch
    if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        // SIGXCPU means RLIMIT_CPU hit, which is the time limit too
        if (sig == SIGXCPU) {
            snprintf(done->reason, sizeof(done->reason), "Wall-clock timeout exceeded (%ds limit).", job->time_limit);
        } else if (signal_words(sig) != NULL) {
            snprintf(done->reason, sizeof(done->reason), "Terminated by signal %d (%s).", sig, signal_words(sig));
        } else {
            snprintf(done->reason, sizeof(done->reason), "Terminated by signal %d.", sig);
        }
        return;
    }

    // it returned from main or called exit()
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 0) {
            done->outcome = OUTCOME_COMPLETED;
            strcpy(done->reason, "Exited with code 0.");
        } else if (code == 127) {
            // our child uses 127 when execvp couldn't find the program
            strcpy(done->reason, "Exited with code 127 (command not found).");
        } else if (code == 126) {
            // our child uses 126 when chdir or the user switch failed
            strcpy(done->reason, "Exited with code 126 (could not run the program or drop privileges).");
        } else {
            snprintf(done->reason, sizeof(done->reason), "Exited with code %d.", code);
        }
        return;
    }

    strcpy(done->reason, "Terminated abnormally.");
}

// kill the job and everything it started
static void kill_job(struct running_job *job, int sig)
{
    // minus pid is the whole process group
    kill(-job->pid, sig);
    kill(job->pid, sig);
}

// the scheduler asked us to stop a job
void stop_job(int job_id, int reason)
{
    for (int i = 0; i < MAX_WORKER_JOBS; i++) {
        struct running_job *job = &me.jobs[i];
        if (!job->used || job->job_id != job_id) {
            continue;
        }

        // remember why, so explain_exit() reports the right outcome
        if (reason == STOP_CANCEL) {
            job->kill_reason = KILL_CANCEL;
            kill_job(job, SIGKILL);
            log_line("[WORKER %d] Killing Job %d (cancelled)", me.id, job_id);
        } else if (reason == STOP_PREEMPT) {
            job->kill_reason = KILL_PREEMPT;
            kill_job(job, SIGKILL);
            log_line("[WORKER %d] Killing Job %d (preempted)", me.id, job_id);
        } else if (reason == STOP_MIGRATE) {
            // SIGTERM first so it can save one last checkpoint, SIGKILL 2s later (spec 14)
            job->kill_reason = KILL_MIGRATE;
            job->sigterm_ms = now_ms();
            kill_job(job, SIGTERM);
            log_line("[WORKER %d] Sent SIGTERM to Job %d for migration", me.id, job_id);
        }
        return;
    }
}

// enforce ram and wall clock limits on a job that is still running
static void enforce_limits(struct running_job *job)
{
    long long now = now_ms();

    // migration grace period is over
    if (job->kill_reason == KILL_MIGRATE) {
        if (now - job->sigterm_ms >= 2000) {
            kill_job(job, SIGKILL);
        }
        return;
    }
    // already being killed for another reason
    if (job->kill_reason != KILL_NONE) {
        return;
    }

    // mac ignores RLIMIT_AS so we watch resident memory ourselves
    if (job->current_ram_mb > job->ram_mb) {
        job->kill_reason = KILL_MEMORY;
        kill_job(job, SIGKILL);
        log_line("[WORKER %d] Job %d went over its RAM limit (%dMB > %dMB), killing it",
                 me.id, job->job_id, job->current_ram_mb, job->ram_mb);
        return;
    }

    // RLIMIT_CPU only counts cpu time, a sleeping job needs this wall clock check
    if (now - job->start_ms >= (long long)job->time_limit * 1000) {
        job->kill_reason = KILL_TIMEOUT;
        kill_job(job, SIGKILL);
        log_line("[WORKER %d] Job %d hit its wall-clock limit (%ds), killing it",
                 me.id, job->job_id, job->time_limit);
    }
}

// the job's process is gone, send the rest of its output and the result
static void finish_job(struct running_job *job, int status)
{
    // anything left in its process group goes too
    kill(-job->pid, SIGKILL);

    // last bits of output and the final checkpoint
    send_new_output(job);
    check_checkpoint(job);

    // build the done message with the final numbers and the reason
    struct msg_job_done done;
    memset(&done, 0, sizeof(done));
    done.job_id = job->job_id;
    done.peak_ram_mb = job->peak_ram_mb;
    done.page_faults = job->page_faults;
    done.cpu_time = job->cpu_time;
    explain_exit(job, status, &done);

    // log it on the worker side too
    if (done.outcome == OUTCOME_FAILED) {
        log_line("[ERROR] Job %d Failed. Diagnosis: %s", job->job_id, done.reason);
    } else if (done.outcome == OUTCOME_COMPLETED) {
        log_line("[WORKER %d] Job %d COMPLETED.", me.id, job->job_id);
    } else {
        log_line("[WORKER %d] Job %d stopped. %s", me.id, job->job_id, done.reason);
    }
    send_packet(me.fd, MSG_WORKER_JOB_DONE, &done, sizeof(done));

    // clean up only after everything was sent (spec 5A)
    if (job->log_fd >= 0) {
        close(job->log_fd);
    }
    remove_job_dir(job->dir);
    job->used = 0;
}

// called a few times a second: output, checkpoints, usage, limits, and finished jobs
void check_jobs(void)
{
    for (int i = 0; i < MAX_WORKER_JOBS; i++) {
        struct running_job *job = &me.jobs[i];
        if (!job->used) {
            continue;
        }

        // stream output and checkpoints while it runs
        send_new_output(job);
        check_checkpoint(job);

        // live usage, the process may already be gone so only keep real numbers
        int ram = 0;
        int faults = 0;
        double cpu = 0.0;
        read_usage(job->pid, &ram, &faults, &cpu);
        if (ram > 0 || faults > 0 || cpu > 0.0) {
            job->current_ram_mb = ram;
            if (ram > job->peak_ram_mb) {
                job->peak_ram_mb = ram;
            }
            job->page_faults = faults;
            job->cpu_time = cpu;
        }

        // has it exited? WNOHANG means don't wait if it's still running
        int status = 0;
        pid_t result = waitpid(job->pid, &status, WNOHANG);
        if (result == 0) {
            // still running, check its limits and look again
            enforce_limits(job);
            result = waitpid(job->pid, &status, WNOHANG);
        }
        // it exited and waitpid reaped it, so no zombie is left
        if (result == job->pid) {
            finish_job(job, status);
        }
    }
}

// how many jobs are running on this worker
int count_jobs(void)
{
    int count = 0;
    for (int i = 0; i < MAX_WORKER_JOBS; i++) {
        if (me.jobs[i].used) {
            count++;
        }
    }
    return count;
}

// 1 minute load average as a percent of our cores (spec 4D)
static int cpu_load_percent(void)
{
    double load = 0.0;
    if (getloadavg(&load, 1) < 1 || me.total_cores <= 0) {
        return 0;
    }
    // load 2.0 on 4 cores is 50%, keep it between 0 and 100
    int pct = (int)(load / me.total_cores * 100.0);
    if (pct > 100) {
        pct = 100;
    }
    if (pct < 0) {
        pct = 0;
    }
    return pct;
}

// every 2 seconds: cpu load plus live numbers for every job
void send_heartbeat(void)
{
    struct msg_worker_heartbeat hb;
    memset(&hb, 0, sizeof(hb));
    hb.worker_id = me.id;
    hb.cpu_load = cpu_load_percent();

    // one telemetry entry per running job
    for (int i = 0; i < MAX_WORKER_JOBS; i++) {
        struct running_job *job = &me.jobs[i];
        if (!job->used) {
            continue;
        }
        struct msg_job_telemetry *t = &hb.jobs[hb.num_jobs];
        t->job_id = job->job_id;
        t->current_ram_mb = job->current_ram_mb;
        t->peak_ram_mb = job->peak_ram_mb;
        t->page_faults = job->page_faults;
        t->cpu_time = job->cpu_time;
        hb.num_jobs++;
    }

    send_packet(me.fd, MSG_WORKER_HEARTBEAT, &hb, sizeof(hb));
}