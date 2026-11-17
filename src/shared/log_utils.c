// logging and small helpers used everywhere
#include "net_utils.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

// the one logging function everything goes through (spec 7)
void log_line(const char *fmt, ...)
{
    // turn the current time into [HH:MM:SS], 24 hour clock
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);

    char stamp[16];
    strftime(stamp, sizeof(stamp), "[%H:%M:%S]", &tm_now);

    // build the message the same way printf would
    char msg[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);

    // flush so the line shows up right away even if stdout is a file
    printf("%s %s\n", stamp, msg);
    fflush(stdout);
}

// add formatted text to the end of buf without going past its size
void append_text(char *buf, size_t size, const char *fmt, ...)
{
    // find where the text currently ends
    size_t used = strlen(buf);
    // buffer is already full, nothing more fits
    if (used + 1 >= size) {
        return;
    }

    // vsnprintf stops at the space that is left, so this can't overflow
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf + used, size - used, fmt, args);
    va_end(args);
}

// state number to the word we print in logs and status
const char *job_state_name(int state)
{
    if (state == JOB_WAITING) return "WAITING";
    if (state == JOB_QUEUED) return "QUEUED";
    if (state == JOB_RUNNING) return "RUNNING";
    if (state == JOB_COMPLETED) return "COMPLETED";
    if (state == JOB_FAILED) return "FAILED";
    if (state == JOB_CANCELLED) return "CANCELLED";
    if (state == JOB_LOST) return "LOST";
    if (state == JOB_FAILED_PERMANENT) return "FAILED_PERMANENT";
    return "UNKNOWN";
}

// worker state number to the word we print in logs and nodes
const char *worker_state_name(int state)
{
    if (state == WORKER_ALIVE) return "ALIVE";
    if (state == WORKER_SUSPECTED) return "SUSPECTED";
    if (state == WORKER_DEAD) return "DEAD";
    if (state == WORKER_DRAINING) return "DRAINING";
    return "UNKNOWN";
}

// "./tests/hello" -> "hello"
const char *file_name_part(const char *path)
{
    // the name starts right after the last slash
    const char *slash = strrchr(path, '/');
    if (slash == NULL) {
        return path;
    }
    return slash + 1;
}

// file modified time in nanoseconds, mac and linux name the field differently
long long file_mtime_ns(const struct stat *st)
{
#ifdef __APPLE__
    return (long long)st->st_mtimespec.tv_sec * 1000000000LL + st->st_mtimespec.tv_nsec;
#else
    return (long long)st->st_mtim.tv_sec * 1000000000LL + st->st_mtim.tv_nsec;
#endif
}

// current time in milliseconds, time() only gives whole seconds
long long now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000LL + tv.tv_usec / 1000;
}
