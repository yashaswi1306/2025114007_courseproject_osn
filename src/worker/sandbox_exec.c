#include "worker.h"
#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

// most words a job's command line can have
#define MAX_ARGS 64

// split "a b 'c d'" into words, quotes keep spaces together
static void split_words(char *text, char **words, int *count)
{
    char *p = text;
    // leave one spot free for the NULL execvp needs at the end
    while (*p != '\0' && *count < MAX_ARGS - 1) {
        // skip spaces
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            break;
        }

        if (*p == '"' || *p == '\'') {
            // quoted word, runs until the matching quote
            char quote = *p;
            p++;
            words[*count] = p;
            (*count)++;
            while (*p != '\0' && *p != quote) {
                p++;
            }
        } else {
            // normal word, runs until a space
            words[*count] = p;
            (*count)++;
            while (*p != '\0' && *p != ' ' && *p != '\t') {
                p++;
            }
        }

        // end the word here by writing a '\0' over the space or quote
        if (*p != '\0') {
            *p = '\0';
            p++;
        }
    }
    words[*count] = NULL;
}

// copy a file and make it executable
static int copy_file(const char *from, const char *to)
{
    FILE *in = fopen(from, "rb");
    if (in == NULL) {
        return -1;
    }
    FILE *out = fopen(to, "wb");
    if (out == NULL) {
        fclose(in);
        return -1;
    }

    // copy 8 KB at a time
    char buf[8192];
    size_t n;
    int ok = 0;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            ok = -1;
            break;
        }
    }
    fclose(in);
    fclose(out);
    // rwxr-xr-x, so the job (even as nobody) can run it
    chmod(to, 0755);
    return ok;
}

// delete every file in a folder (not recursive, our folders are flat)
static void empty_folder(const char *dir)
{
    DIR *d = opendir(dir);
    if (d == NULL) {
        return;
    }
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        // . and .. are not real files
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        char path[BIG_PATH];
        snprintf(path, sizeof(path), "%s/%s", dir, entry->d_name);
        unlink(path);
    }
    closedir(d);
}

// remove /tmp/osn_job_<id> and its checkpoint folder
void remove_job_dir(const char *dir)
{
    // safety check so we never delete anything else
    if (strncmp(dir, "/tmp/osn_job_", 13) != 0) {
        return;
    }
    // the checkpoint folder first, a folder must be empty before rmdir works
    char ckpt_dir[BIG_PATH];
    snprintf(ckpt_dir, sizeof(ckpt_dir), "%s/checkpoint", dir);
    empty_folder(ckpt_dir);
    rmdir(ckpt_dir);
    empty_folder(dir);
    rmdir(dir);
}

// kill every job, used when we lose the scheduler or shut down
void kill_all_jobs(void)
{
    for (int i = 0; i < MAX_WORKER_JOBS; i++) {
        struct running_job *job = &me.jobs[i];
        if (!job->used) {
            continue;
        }
        // minus pid means the whole process group, so children die too
        kill(-job->pid, SIGKILL);
        kill(job->pid, SIGKILL);
        // reap it so it doesn't stay a zombie
        waitpid(job->pid, NULL, 0);
        if (job->log_fd >= 0) {
            close(job->log_fd);
        }
        log_line("[WORKER %d] Job %d killed (worker shutting down or lost scheduler)", me.id, job->job_id);
        remove_job_dir(job->dir);
        job->used = 0;
    }
}

// chown a path to nobody and complain if it doesn't work
static void give_to_nobody(const char *path, uid_t uid, gid_t gid)
{
    if (chown(path, uid, gid) != 0) {
        log_line("[WORKER %d] Warning: chown %s to nobody failed", me.id, path);
    }
}

// write the checkpoint the scheduler sent into the job's folder (spec 14)
static void restore_checkpoint(struct running_job *job, const struct msg_assign_job *a)
{
    // only if this job has one and it's the one we were sent
    if (!a->has_checkpoint || !me.ckpt.valid || me.ckpt.job_id != a->job_id) {
        return;
    }

    // the job reads $OSN_CHECKPOINT_DIR/state when it starts
    char path[BIG_PATH];
    snprintf(path, sizeof(path), "%s/state", job->ckpt_dir);
    FILE *fp = fopen(path, "wb");
    if (fp != NULL) {
        fwrite(me.ckpt.data, 1, (size_t)me.ckpt.len, fp);
        fclose(fp);
    }

    // remember it so we don't send the same checkpoint straight back
    struct stat st;
    if (stat(path, &st) == 0) {
        job->ckpt_mtime = file_mtime_ns(&st);
        job->ckpt_size = st.st_size;
        job->ckpt_inode = (long long)st.st_ino;
    }
}

// set one resource limit, soft and hard the same so the job can't raise it back
static void set_limit(int which, rlim_t value)
{
    struct rlimit rl;
    rl.rlim_cur = value;
    rl.rlim_max = value;
    setrlimit(which, &rl);
}

// child side: lock the job down and exec it, never returns
static void run_child(struct running_job *job, const struct msg_assign_job *a, int out_fd,
                      int drop, uid_t uid, gid_t gid)
{
    // own process group so we can kill the job and anything it forks
    setpgid(0, 0);
    // the worker ignores or catches these, the job should get the normal behaviour
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);

    // stdout and stderr go to output.log, not our terminal (spec 5B)
    dup2(out_fd, STDOUT_FILENO);
    dup2(out_fd, STDERR_FILENO);
    // close every other fd we inherited, the job shouldn't touch our sockets
    for (int fd = 3; fd < 1024; fd++) {
        close(fd);
    }

    // 1. its own working directory
    if (chdir(job->dir) != 0) {
        perror("chdir");
        _exit(126);
    }
    // tells the job where to save checkpoints (spec 14)
    setenv("OSN_CHECKPOINT_DIR", job->ckpt_dir, 1);

    // 2. drop privileges, group first then user, and stop if it fails
    if (me.is_root) {
        if (!drop || setgroups(0, NULL) != 0 || setgid(gid) != 0 || setuid(uid) != 0) {
            fprintf(stderr, "could not switch to user nobody, not running the job\n");
            _exit(126);
        }
    }

    // 3. cpu time limit, the kernel sends SIGXCPU when it runs out
    set_limit(RLIMIT_CPU, (rlim_t)a->time_limit);

    // 4. memory limit (address space)
    set_limit(RLIMIT_AS, (rlim_t)a->ram_mb * 1024 * 1024);

    // 5. fork bomb guard, as our own user (no sudo) we leave room for our other programs
    if (me.is_root) {
        set_limit(RLIMIT_NPROC, JOB_NPROC_LIMIT);
    } else {
        set_limit(RLIMIT_NPROC, 1024);
    }

    // keep output.log from filling the disk
    set_limit(RLIMIT_FSIZE, JOB_FILE_LIMIT);

    // build argv: the program then its arguments
    char *words[MAX_ARGS];
    int count = 0;
    char prog[FILE_LEN + 4];
    char cmd_copy[PATH_LEN];
    char args_copy[PATH_LEN];

    if (a->file_sent) {
        // shipped file was copied into our folder
        snprintf(prog, sizeof(prog), "./%s", a->exec_name);
        words[0] = prog;
        words[1] = NULL;
        count = 1;
    } else {
        // run by name or path, execvp searches PATH for us
        strcpy(cmd_copy, a->binary);
        split_words(cmd_copy, words, &count);
    }
    // then the extra arguments after the program
    strcpy(args_copy, a->args);
    split_words(args_copy, words, &count);

    // replaces this process with the job's program, only returns if it failed
    if (count > 0) {
        execvp(words[0], words);
    }
    // exec failed, 127 means command not found
    perror("execvp");
    _exit(127);
}

// get a job from the scheduler running in its own sandbox (spec 5A)
void start_job(const struct msg_assign_job *a)
{
    // find an empty slot
    struct running_job *job = NULL;
    for (int i = 0; i < MAX_WORKER_JOBS; i++) {
        if (!me.jobs[i].used) {
            job = &me.jobs[i];
            break;
        }
    }
    if (job == NULL) {
        log_line("[WORKER %d] Error: no free job slot for Job %d", me.id, a->job_id);
        return;
    }

    // find the program in our cache, ask for it again if it vanished (spec 13)
    char cached[BIG_PATH] = "";
    if (a->file_sent) {
        if (find_cached_file(a->hash, cached, sizeof(cached)) < 0) {
            log_line("[WORKER %d] Cache miss for Job %d (sha1 %.8s...), asking for the file again",
                     me.id, a->job_id, a->hash);
            struct msg_cache_miss miss;
            memset(&miss, 0, sizeof(miss));
            miss.job_id = a->job_id;
            strcpy(miss.hash, a->hash);
            send_packet(me.fd, MSG_WORKER_CACHE_MISS, &miss, sizeof(miss));
            // the scheduler will send the file and this job again
            return;
        }
        // touching the file marks it as recently used for the LRU
        utimes(cached, NULL);
    }

    // fill in the slot from the assign message
    memset(job, 0, sizeof(*job));
    job->job_id = a->job_id;
    job->cores = a->cores;
    job->ram_mb = a->ram_mb;
    job->gpu = a->gpu;
    job->time_limit = a->time_limit;
    strcpy(job->hash, a->hash);
    snprintf(job->dir, sizeof(job->dir), "/tmp/osn_job_%d", a->job_id);
    snprintf(job->ckpt_dir, sizeof(job->ckpt_dir), "/tmp/osn_job_%d/checkpoint", a->job_id);

    // fresh folder for the job
    remove_job_dir(job->dir);
    mkdir(job->dir, 0755);
    mkdir(job->ckpt_dir, 0755);

    restore_checkpoint(job, a);
    // the checkpoint is used up now
    if (me.ckpt.valid && me.ckpt.job_id == a->job_id) {
        free(me.ckpt.data);
        me.ckpt.data = NULL;
        me.ckpt.valid = 0;
    }

    // put a copy of the program in the job folder
    char exec_path[BIG_PATH] = "";
    if (a->file_sent) {
        snprintf(exec_path, sizeof(exec_path), "%s/%s", job->dir, a->exec_name);
        if (copy_file(cached, exec_path) < 0) {
            log_line("[WORKER %d] Warning: could not copy program for Job %d", me.id, a->job_id);
        }
    }

    // the file the job's stdout and stderr will go into
    char log_path[BIG_PATH];
    snprintf(log_path, sizeof(log_path), "%s/output.log", job->dir);
    int out_fd = open(log_path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (out_fd < 0) {
        log_line("[WORKER %d] Error: could not create %s", me.id, log_path);
        remove_job_dir(job->dir);
        return;
    }

    // as root, hand the whole folder to nobody so the job can use its files
    uid_t uid = 0;
    gid_t gid = 0;
    int drop = 0;
    if (me.is_root) {
        struct passwd *pw = getpwnam("nobody");
        if (pw != NULL) {
            uid = pw->pw_uid;
            gid = pw->pw_gid;
            drop = 1;
            give_to_nobody(job->dir, uid, gid);
            give_to_nobody(job->ckpt_dir, uid, gid);
            give_to_nobody(log_path, uid, gid);
            if (exec_path[0] != '\0') {
                give_to_nobody(exec_path, uid, gid);
            }
            // a restored checkpoint must be readable and writable by the job too
            char state_path[BIG_PATH];
            snprintf(state_path, sizeof(state_path), "%s/state", job->ckpt_dir);
            if (access(state_path, F_OK) == 0) {
                give_to_nobody(state_path, uid, gid);
            }
        } else {
            log_line("[WORKER %d] Warning: user 'nobody' not found, Job %d won't run", me.id, a->job_id);
        }
    }

    // our own read end of output.log, non blocking so reading never waits
    job->log_fd = open(log_path, O_RDONLY | O_NONBLOCK);

    log_line("[WORKER %d] Job %d ASSIGNED, forking...", me.id, a->job_id);

    pid_t pid = fork();
    if (pid < 0) {
        // fork failed, undo everything
        log_line("[WORKER %d] Error: fork failed for Job %d", me.id, a->job_id);
        close(out_fd);
        if (job->log_fd >= 0) {
            close(job->log_fd);
        }
        remove_job_dir(job->dir);
        return;
    }
    if (pid == 0) {
        // we are the child now
        run_child(job, a, out_fd, drop, uid, gid);
    }

    // parent: remember the job and start the clock
    close(out_fd);
    job->used = 1;
    job->pid = pid;
    job->start_ms = now_ms();
    job->kill_reason = KILL_NONE;
}