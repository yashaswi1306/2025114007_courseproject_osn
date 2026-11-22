// client data structure and the functions commands.c provides
#ifndef CLIENT_H
#define CLIENT_H

#include "cluster_protocol.h"
#include "net_utils.h"

// everything the client knows
struct client_info {
    int fd;              // tcp connection to the scheduler
    int discovery_port;
    int has_fallback;    // 1 if an ip and port were given on the command line
    char fallback_ip[64];
    int fallback_port;

    char name[NAME_LEN]; // our username, reused on every reconnect
    int waiting_reply;   // sent a command, waiting for the answer
    int waiting_logs;    // printing the output of a logs command
    int following;       // logs -f is running
    int prompt_shown;    // "client> " is on the screen
    char last_char;      // last char of log output we printed
};

// commands.c
int valid_username(const char *name);  // 1 to 31 allowed characters
int run_command(const char *line);  // 0 ok, 1 quit, -1 lost the scheduler

// the one client, lives in main.c
extern struct client_info me;

#endif