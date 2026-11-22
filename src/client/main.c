#include "client.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

// how many times we try reconnecting if the scheduler goes down
#define RECONNECT_TRIES 5

// all client state lives here
struct client_info me;

// set by Ctrl+C, checked in the main loop
static volatile sig_atomic_t got_ctrl_c = 0;

// signal handlers should do as little as possible, so just set a flag
static void on_ctrl_c(int sig)
{
    (void)sig;
    got_ctrl_c = 1;
}

// keep asking until we get a valid username
static int ask_username(void)
{
    // skipped if -user already gave us a valid name
    while (!valid_username(me.name)) {
        printf("Username: ");
        fflush(stdout);

        char line[128];
        if (fgets(line, sizeof(line), stdin) == NULL) {
            // stdin is closed, so we can't ask for a name
            return -1;
        }
        // remove the newline from fgets
        line[strcspn(line, "\r\n")] = '\0';

        if (valid_username(line)) {
            strcpy(me.name, line);
        } else {
            printf("[Client] Invalid username (1 to 31 letters, digits, '_', '-' or '.').\n");
        }
    }
    return 0;
}

// find the scheduler, connect and send our username (spec 3)
static int connect_and_login(int first_time)
{
    char ip[64];
    int port = 0;

    // try discovery first, use the command line address only if it fails
    if (discover_scheduler(me.discovery_port, ip, sizeof(ip), &port) < 0) {
        if (!me.has_fallback) {
            fprintf(stderr, "[Client] Error: UDP discovery failed and no fallback IP and port were given.\n");
            return -1;
        }
        strcpy(ip, me.fallback_ip);
        port = me.fallback_port;
        printf("No discovery reply, using fallback %s:%d.\n", ip, port);
    }

    int fd = connect_tcp(ip, port);
    if (fd < 0) {
        fprintf(stderr, "[Client] Error: could not connect to Scheduler at %s:%d.\n", ip, port);
        return -1;
    }
    if (first_time) {
        printf("[Client] Connected to Scheduler.\n");
    }

    // only asks for a name the first time, reconnects reuse the same one
    if (ask_username() < 0) {
        close(fd);
        return -1;
    }

    // send the username as the first message
    struct msg_client_login login;
    memset(&login, 0, sizeof(login));
    strcpy(login.username, me.name);
    if (send_packet(fd, MSG_CLIENT_LOGIN, &login, sizeof(login)) < 0) {
        close(fd);
        return -1;
    }

    // wait for the scheduler to confirm the login
    struct packet_header hdr;
    if (recv_header(fd, &hdr) < 0 || hdr.type != MSG_CLIENT_LOGIN_ACK || skip_bytes(fd, hdr.length) < 0) {
        close(fd);
        return -1;
    }

    me.fd = fd;
    if (first_time) {
        printf("Logged in as %s.\n", me.name);
    }
    fflush(stdout);
    return 0;
}

// lost the scheduler: try reconnecting a few times without asking for the name again
static int reconnect(void)
{
    if (me.fd >= 0) {
        close(me.fd);
        me.fd = -1;
    }

    // any pending reply or logs from the old connection are gone
    me.waiting_reply = 0;
    me.waiting_logs = 0;
    me.following = 0;
    me.prompt_shown = 0;

    printf("\n[Client] Lost connection to the scheduler, reconnecting...\n");
    fflush(stdout);
    for (int i = 0; i < RECONNECT_TRIES; i++) {
        if (connect_and_login(0) == 0) {
            printf("[Client] Reconnected as %s.\n", me.name);
            return 0;
        }
        sleep(1);
    }
    printf("[Client] Could not reconnect, giving up.\n");
    return -1;
}

// print one message from the scheduler, -1 if the connection broke
static int read_from_scheduler(void)
{
    struct packet_header hdr;
    if (recv_header(me.fd, &hdr) < 0) {
        return -1;
    }

    // read the message body based on the length in the header
    char *text = read_body_alloc(me.fd, &hdr);
    if (text == NULL) {
        return -1;
    }

    if (hdr.type == MSG_SCHED_EVENT) {
        // events can arrive even when the user isn't running a command
        if (me.prompt_shown) {
            printf("\n");
            me.prompt_shown = 0;
        }
        printf("%s\n", text);
    } else if (hdr.type == MSG_SCHED_REPLY) {
        // command finished, so we can show the prompt again
        printf("%s\n", text);
        me.waiting_reply = 0;
        me.prompt_shown = 0;
    } else if (hdr.type == MSG_SCHED_LOG_CHUNK) {
        // ignore chunks if we aren't waiting for logs or following them anymore
        if ((me.waiting_logs || me.following) && hdr.length > 0) {
            fwrite(text, 1, (size_t)hdr.length, stdout);
            me.last_char = text[hdr.length - 1];
        }
    } else if (hdr.type == MSG_SCHED_LOG_EOF) {
        // put the footer on a new line if the logs didn't end with one
        if (me.last_char != '\0' && me.last_char != '\n') {
            printf("\n");
        }
        // print the footer, like "-- Job 5 finished --", if there is one
        if (text[0] != '\0') {
            printf("%s\n", text);
        }
        me.last_char = '\0';
        me.waiting_logs = 0;
        me.following = 0;
        me.prompt_shown = 0;
    }

    fflush(stdout);
    free(text);
    return 0;
}

// true when we're not waiting on anything and can take a new command
static int ready_for_input(void)
{
    return !me.waiting_reply && !me.waiting_logs && !me.following;
}

int main(int argc, char **argv)
{
    // writing to a closed socket shouldn't kill the client
    signal(SIGPIPE, SIG_IGN);

    // catch Ctrl+C ourselves so logs -f can go back to the prompt
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_ctrl_c;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);

    // no buffering on stdin, otherwise select() can miss lines already read
    setvbuf(stdin, NULL, _IONBF, 0);

    me.fd = -1;
    me.discovery_port = DEFAULT_DISCOVERY_PORT;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-user") == 0 && i + 1 < argc) {
            i++;
            // if the name is invalid, just ask for one later
            if (valid_username(argv[i])) {
                strcpy(me.name, argv[i]);
            } else {
                fprintf(stderr, "[Client] Warning: invalid -user '%s', you will be asked for a name.\n", argv[i]);
            }
        } else if (strcmp(argv[i], "-discovery-port") == 0 && i + 1 < argc) {
            i++;
            me.discovery_port = atoi(argv[i]);
        } else if (!me.has_fallback && argv[i][0] != '-' && i + 1 < argc) {
            // first two plain arguments are the fallback IP and port
            me.has_fallback = 1;
            snprintf(me.fallback_ip, sizeof(me.fallback_ip), "%s", argv[i]);
            i++;
            me.fallback_port = atoi(argv[i]);
        } else {
            fprintf(stderr, "Usage: %s [<scheduler_ip> <scheduler_port>] [-user <username>] [-discovery-port <port>]\n", argv[0]);
            return 1;
        }
    }

    if (connect_and_login(1) < 0) {
        return 1;
    }

    // becomes 1 when stdin closes (Ctrl+D or end of a piped file)
    int stdin_done = 0;

    while (1) {
        // handle Ctrl+C
        if (got_ctrl_c) {
            got_ctrl_c = 0;
            if (!me.following) {
                // Ctrl+C at the prompt quits the client
                printf("\n");
                break;
            }
            // during logs -f, Ctrl+C just stops following and returns to the prompt
            send_packet(me.fd, MSG_CLIENT_LOGS_UNSUB, NULL, 0);
            me.following = 0;
            me.waiting_logs = 0;
            me.last_char = '\0';
            me.prompt_shown = 0;
            printf("\n");
        }

        // if stdin is closed and we're not waiting for anything, we're done
        if (stdin_done && ready_for_input()) {
            break;
        }

        // show the prompt once we're ready for another command
        if (ready_for_input() && !me.prompt_shown) {
            printf("client> ");
            fflush(stdout);
            me.prompt_shown = 1;
        }

        // always watch the scheduler, but only watch stdin when we can take a command
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(me.fd, &rfds);
        int max_fd = me.fd;
        int watch_stdin = !stdin_done && ready_for_input();
        if (watch_stdin) {
            FD_SET(STDIN_FILENO, &rfds);
        }

        // wake up every 0.2 seconds so we can notice Ctrl+C
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 200000;

        int ready = select(max_fd + 1, &rfds, NULL, NULL, &tv);
        if (ready < 0) {
            // Ctrl+C can interrupt select(), just go back to the top of the loop
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        // timeout means nothing happened, check again
        if (ready == 0) {
            continue;
        }

        // check for a message from the scheduler, or a broken connection
        if (FD_ISSET(me.fd, &rfds) && read_from_scheduler() < 0) {
            if (reconnect() < 0) {
                break;
            }
            continue;
        }

        // check if the user typed a line
        if (watch_stdin && FD_ISSET(STDIN_FILENO, &rfds)) {
            char line[1024];
            if (fgets(line, sizeof(line), stdin) == NULL) {
                stdin_done = 1;
                continue;
            }
            me.prompt_shown = 0;

            int result = run_command(line);
            if (result == 1) {
                // exit or quit
                break;
            }
            if (result < 0) {
                // if sending failed, reconnect and try the command once more
                if (reconnect() < 0) {
                    break;
                }
                if (run_command(line) < 0) {
                    printf("[Client] Command failed again, please retry.\n");
                }
            }
        }
    }
    if (me.fd >= 0) {
        close(me.fd);
    }
    return 0;
}
