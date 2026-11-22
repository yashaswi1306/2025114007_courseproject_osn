#include "client.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// most words one command line can have
#define MAX_WORDS 64

// usernames can have 1 to 31 letters, digits, '_' , '-' or '.'
int valid_username(const char *name)
{
    int len = (int)strlen(name);
    // NAME_LEN is 32, so we need one character for '\0'
    if (len < 1 || len >= NAME_LEN) {
        return 0;
    }
    for (int i = 0; i < len; i++) {
        char ch = name[i];
        if (!isalnum((unsigned char)ch) && ch != '_' && ch != '-' && ch != '.') {
            return 0;
        }
    }
    return 1;
}

// split a line into words, keeping quoted text together
static int split_words(char *line, char **words)
{
    int count = 0;
    char *p = line;

    // leave one slot for the NULL at the end
    while (*p != '\0' && count < MAX_WORDS - 1) {
        // skip spaces and the newline from fgets
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            p++;
        }
        if (*p == '\0') {
            break;
        }

        if (*p == '"' || *p == '\'') {
            // everything until the matching quote is one word
            char quote = *p;
            p++;
            words[count] = p;
            count++;
            while (*p != '\0' && *p != quote) {
                p++;
            }
        } else {
            // normal word ends at whitespace
            words[count] = p;
            count++;
            while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
                p++;
            }
        }

        // replace the space or closing quote with '\0' to end this word
        if (*p != '\0') {
            *p = '\0';
            p++;
        }
    }
    words[count] = NULL;
    return count;
}

// these flags belong to submit, anything else before them is a program argument
static int is_submit_flag(const char *word)
{
    const char *flags[] = { "-cores", "-ram", "-time", "-prio", "-gpu", "-group",
                            "-depends-on", "-preemptible", "-every", NULL };
    for (int i = 0; flags[i] != NULL; i++) {
        if (strcmp(word, flags[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

// add one argument to the args string, keeping spaces inside quotes
static void add_arg(char *args, size_t size, const char *word)
{
    if (args[0] != '\0') {
        append_text(args, size, " ");
    }
    // quotes make sure the worker sees this as one argument
    if (strchr(word, ' ') != NULL) {
        append_text(args, size, "\"%s\"", word);
    } else {
        append_text(args, size, "%s", word);
    }
}

// turn ./prog into a full path so the scheduler can find it
static void set_binary(struct msg_submit_req *req, const char *path)
{
    snprintf(req->binary, sizeof(req->binary), "%s", path);

    // plain names like "ls" are looked up using PATH on the worker
    if (strchr(path, '/') == NULL) {
        return;
    }
    // realpath gives us the full path from /
    char *full = realpath(path, NULL);
    if (full != NULL) {
        if (strlen(full) < sizeof(req->binary)) {
            strcpy(req->binary, full);
        }
        free(full);
    }
    // if realpath fails, the job will fail with code 127
}

// printed when submit is used wrong
static void submit_usage(void)
{
    printf("[Client] Usage: submit <binary> [args...] -cores <num> -ram <MB> -time <sec> -prio <1-3> "
           "[-gpu <num>] [-depends-on <list>] [-group <id>] [-preemptible] [-every <sec>]\n");
}

// submit <binary> [args] <flags>
static int do_submit(int count, char **words)
{
    if (count < 2) {
        submit_usage();
        return 0;
    }

    // -1 means the user didn't give this value
    struct msg_submit_req req;
    memset(&req, 0, sizeof(req));
    req.cores = -1;
    req.ram_mb = -1;
    req.time_sec = -1;
    req.prio = -1;

    // if the binary and its first args are in quotes, split them here
    char first[PATH_LEN];
    snprintf(first, sizeof(first), "%s", words[1]);
    char *space = strchr(first, ' ');
    if (space != NULL) {
        *space = '\0';
        snprintf(req.args, sizeof(req.args), "%s", space + 1);
    }
    set_binary(&req, first);

    int seen_flag = 0;
    for (int i = 2; i < count; i++) {
        const char *w = words[i];

        // before the first submit flag, words are just program args (like ls -l)
        if (!is_submit_flag(w)) {
            if (seen_flag) {
                printf("[Client] Error: unknown submit flag '%s'.\n", w);
                return 0;
            }
            add_arg(req.args, sizeof(req.args), w);
            continue;
        }
        seen_flag = 1;

        // -preemptible is the only flag that doesn't need a value
        if (strcmp(w, "-preemptible") == 0) {
            req.preemptible = 1;
            continue;
        }
        // all the other flags need a value after them
        if (i + 1 >= count) {
            printf("[Client] Error: %s needs a value.\n", w);
            return 0;
        }
        i++;
        const char *value = words[i];

        if (strcmp(w, "-cores") == 0) {
            req.cores = atoi(value);
        } else if (strcmp(w, "-ram") == 0) {
            req.ram_mb = atoi(value);
        } else if (strcmp(w, "-time") == 0) {
            req.time_sec = atoi(value);
        } else if (strcmp(w, "-prio") == 0) {
            req.prio = atoi(value);
        } else if (strcmp(w, "-gpu") == 0) {
            req.gpu = atoi(value);
        } else if (strcmp(w, "-group") == 0) {
            req.group_id = atoi(value);
            if (req.group_id <= 0) {
                printf("[Client] Error: -group needs a positive number.\n");
                return 0;
            }
        } else if (strcmp(w, "-depends-on") == 0) {
            // the scheduler checks the ids, we just pass the list along
            snprintf(req.depends_on, sizeof(req.depends_on), "%s", value);
        } else if (strcmp(w, "-every") == 0) {
            req.every_sec = atoi(value);
            if (req.every_sec <= 0) {
                printf("[Client] Error: -every needs a positive number of seconds.\n");
                return 0;
            }
        }
    }

    // check that all required flags were given valid values
    if (req.cores <= 0 || req.ram_mb <= 0 || req.time_sec <= 0 || req.prio < 1 || req.prio > 3 || req.gpu < 0) {
        printf("[Client] Error: missing or invalid required flags (-cores, -ram, -time, -prio <1-3>).\n");
        return 0;
    }

    if (send_packet(me.fd, MSG_CLIENT_SUBMIT_REQ, &req, sizeof(req)) < 0) {
        return -1;
    }
    // wait for the job id before showing the prompt again
    me.waiting_reply = 1;
    return 0;
}

// send a command that only needs one number (status, cancel, migrate, cancel-cron)
static int send_number(int type, const char *usage, int count, char **words)
{
    if (count < 2) {
        printf("[Client] Usage: %s\n", usage);
        return 0;
    }
    int number = atoi(words[1]);
    if (send_packet(me.fd, type, &number, sizeof(number)) < 0) {
        return -1;
    }
    me.waiting_reply = 1;
    return 0;
}

// send a command with no extra data (nodes, crons)
static int send_simple(int type)
{
    if (send_packet(me.fd, type, NULL, 0) < 0) {
        return -1;
    }
    me.waiting_reply = 1;
    return 0;
}

// logs <id> [-f]
static int do_logs(int count, char **words)
{
    if (count < 2) {
        printf("[Client] Usage: logs <job_id> [-f]\n");
        return 0;
    }

    struct msg_logs_req req;
    req.job_id = atoi(words[1]);
    req.follow = (count >= 3 && strcmp(words[2], "-f") == 0);

    if (send_packet(me.fd, MSG_CLIENT_LOGS_REQ, &req, sizeof(req)) < 0) {
        return -1;
    }
    // log output can arrive in multiple chunks
    me.last_char = '\0';
    me.waiting_logs = 1;
    me.following = req.follow;
    return 0;
}

// run one line typed at the prompt: 0 = ok, 1 = quit, -1 = lost the scheduler
int run_command(const char *line)
{
    // split_words changes the string, so make a copy first
    char copy[1024];
    snprintf(copy, sizeof(copy), "%s", line);

    char *words[MAX_WORDS];
    int count = split_words(copy, words);
    // empty line, just show the prompt again
    if (count == 0) {
        return 0;
    }
    const char *cmd = words[0];

    // check which command the user entered
    if (strcmp(cmd, "exit") == 0 || strcmp(cmd, "quit") == 0) {
        return 1;
    }
    if (strcmp(cmd, "nodes") == 0) {
        return send_simple(MSG_CLIENT_NODES_REQ);
    }
    if (strcmp(cmd, "crons") == 0) {
        return send_simple(MSG_CLIENT_CRONS_REQ);
    }
    if (strcmp(cmd, "submit") == 0) {
        return do_submit(count, words);
    }
    if (strcmp(cmd, "logs") == 0) {
        return do_logs(count, words);
    }
    if (strcmp(cmd, "status") == 0) {
        return send_number(MSG_CLIENT_STATUS_REQ, "status <job_id>", count, words);
    }
    if (strcmp(cmd, "cancel") == 0) {
        return send_number(MSG_CLIENT_CANCEL_REQ, "cancel <job_id>", count, words);
    }
    if (strcmp(cmd, "migrate") == 0) {
        return send_number(MSG_CLIENT_MIGRATE_REQ, "migrate <job_id>", count, words);
    }
    if (strcmp(cmd, "cancel-cron") == 0) {
        return send_number(MSG_CLIENT_CANCEL_CRON, "cancel-cron <template_id>", count, words);
    }

    printf("[Client] Unknown command '%s'. Available: nodes, submit, status, logs, cancel, migrate, crons, cancel-cron, exit\n", cmd);
    return 0;
}
