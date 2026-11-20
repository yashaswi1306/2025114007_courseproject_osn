// scheduler entry point: reads the command line and runs the one select() event loop (spec 4A)
#include "scheduler.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

// how many fresh connections can wait for their first packet at once
#define MAX_NEW_CONNS 64

// all scheduler state lives here
struct scheduler sched;

// sockets that connected but haven't said if they are a worker or a client yet
static int new_conns[MAX_NEW_CONNS];

// printed when the command line is wrong
static void print_usage(const char *prog)
{
    fprintf(stderr, "Usage: %s <port> <FIFO|PRIORITY> [-discovery-port <port>]\n", prog);
}

// read the command line, returns -1 if something is wrong
static int read_args(int argc, char **argv)
{
    // -1 means "not given yet"
    sched.port = -1;
    sched.algo = -1;
    sched.discovery_port = DEFAULT_DISCOVERY_PORT;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-discovery-port") == 0 && i + 1 < argc) {
            // the number after the flag is the udp port
            i++;
            sched.discovery_port = atoi(argv[i]);
        } else if (sched.port < 0) {
            // first plain word is the tcp port
            sched.port = atoi(argv[i]);
            if (sched.port <= 0 || sched.port > 65535) {
                fprintf(stderr, "Invalid TCP port: %s\n", argv[i]);
                return -1;
            }
        } else if (sched.algo < 0 && strcmp(argv[i], "FIFO") == 0) {
            sched.algo = ALGO_FIFO;
        } else if (sched.algo < 0 && strcmp(argv[i], "PRIORITY") == 0) {
            sched.algo = ALGO_PRIORITY;
        } else {
            fprintf(stderr, "Unknown argument '%s'\n", argv[i]);
            return -1;
        }
    }

    // both the port and the algorithm are required
    if (sched.port < 0 || sched.algo < 0) {
        return -1;
    }
    return 0;
}

// add fd to a select set and keep track of the biggest fd
static void watch_fd(int fd, fd_set *set, int *max_fd)
{
    FD_SET(fd, set);
    if (fd > *max_fd) {
        *max_fd = fd;
    }
}

// accept a new tcp connection and park it until its first packet arrives
static void accept_connection(void)
{
    int fd = accept(sched.listen_fd, NULL, NULL);
    if (fd < 0) {
        return;
    }

    // put it in the first empty spot of the waiting list
    for (int i = 0; i < MAX_NEW_CONNS; i++) {
        if (new_conns[i] < 0) {
            new_conns[i] = fd;
            return;
        }
    }

    // too many half-open connections, just drop this one
    close(fd);
}

// the first packet tells us if this is a worker or a client
static void handle_first_packet(int fd)
{
    struct packet_header hdr;
    if (recv_header(fd, &hdr) < 0) {
        close(fd);
        return;
    }

    if (hdr.type == MSG_WORKER_REGISTER) {
        // it's a worker saying hello with its capacity
        struct msg_worker_register reg;
        if (read_body(fd, &hdr, &reg, sizeof(reg)) < 0) {
            close(fd);
            return;
        }
        register_worker(fd, &reg);
    } else if (hdr.type == MSG_CLIENT_LOGIN) {
        // it's a client sending its username
        struct msg_client_login login;
        if (read_body(fd, &hdr, &login, sizeof(login)) < 0) {
            close(fd);
            return;
        }
        // make sure the name ends even if the client sent junk
        login.username[NAME_LEN - 1] = '\0';
        login_client(fd, &login);
    } else {
        // we don't know what this is, hang up
        close(fd);
    }
}

// read one message from a worker
static void read_from_worker(struct worker *w)
{
    struct packet_header hdr;
    // reading failed, the worker went away
    if (recv_header(w->fd, &hdr) < 0) {
        worker_disconnected(w);
        return;
    }
    handle_worker_message(w, &hdr);
}

// read one message from a client
static void read_from_client(struct client *c)
{
    struct packet_header hdr;
    // reading failed, the client went away
    if (recv_header(c->fd, &hdr) < 0) {
        client_disconnected(c);
        return;
    }
    handle_client_message(c, &hdr);
}

// write out whatever is waiting in the outboxes
static void flush_outboxes(fd_set *wfds)
{
    // workers: send if the socket has room
    for (int i = 0; i < MAX_WORKERS; i++) {
        struct worker *w = &sched.workers[i];
        if (w->used && w->fd >= 0 && FD_ISSET(w->fd, wfds)) {
            if (flush_outbox(w->fd, &w->out) < 0) {
                worker_disconnected(w);
            }
        }
    }

    // clients: same, plus drop anyone who stopped reading
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &sched.clients[i];
        if (!c->used || c->fd < 0) {
            continue;
        }
        if (FD_ISSET(c->fd, wfds) && flush_outbox(c->fd, &c->out) < 0) {
            client_disconnected(c);
            continue;
        }
        // a client that stopped reading would make us hold its data forever
        if (outbox_waiting(&c->out) > MAX_CLIENT_BACKLOG) {
            log_line("[SCHEDULER] Client '%s' is not reading its messages, dropping it", c->name);
            client_disconnected(c);
        }
    }
}

// things we do once every second
static void every_second(void)
{
    // cron templates that are due drop a new job in the queue
    cron_tick();
    // quiet workers become SUSPECTED or DEAD
    check_heartbeats();
    // waiting jobs whose dependencies finished move on
    check_dependencies();
    // try to start queued jobs at least once a second (spec 4A)
    schedule_jobs();
}

int main(int argc, char **argv)
{
    // a client closing its socket shouldn't kill us
    signal(SIGPIPE, SIG_IGN);

    if (read_args(argc, argv) < 0) {
        print_usage(argv[0]);
        return 1;
    }

    // ids the spec expects: workers from 1001, jobs and crons from 1
    sched.next_worker_id = 1001;
    sched.next_job_id = 1;
    sched.next_cron_id = 1;

    // tcp socket for workers and clients
    sched.listen_fd = make_tcp_server(sched.port);
    if (sched.listen_fd < 0) {
        perror("tcp listen");
        return 1;
    }
    // udp socket for discovery
    sched.udp_fd = make_udp_server(sched.discovery_port);
    if (sched.udp_fd < 0) {
        perror("udp discovery");
        return 1;
    }

    // -1 marks an empty spot in the waiting list
    for (int i = 0; i < MAX_NEW_CONNS; i++) {
        new_conns[i] = -1;
    }

    const char *algo_name = "PRIORITY";
    if (sched.algo == ALGO_FIFO) {
        algo_name = "FIFO";
    }
    log_line("[SCHEDULER] Started on port %d. Algorithm: %s", sched.port, algo_name);
    log_line("[SCHEDULER] Discovery responder listening on UDP port %d.", sched.discovery_port);
    log_line("[SCHEDULER] Listening for incoming connections...");

    // remembers which second we last ran every_second() in
    time_t last_tick = time(NULL);

    while (1) {
        // select() needs fresh sets every time round
        fd_set rfds;
        fd_set wfds;
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        int max_fd = 0;

        // what we want to read from
        watch_fd(sched.listen_fd, &rfds, &max_fd);
        watch_fd(sched.udp_fd, &rfds, &max_fd);
        for (int i = 0; i < MAX_NEW_CONNS; i++) {
            if (new_conns[i] >= 0) {
                watch_fd(new_conns[i], &rfds, &max_fd);
            }
        }
        for (int i = 0; i < MAX_WORKERS; i++) {
            struct worker *w = &sched.workers[i];
            if (w->used && w->fd >= 0) {
                watch_fd(w->fd, &rfds, &max_fd);
                // only ask about writing if we have something to write
                if (outbox_waiting(&w->out) > 0) {
                    watch_fd(w->fd, &wfds, &max_fd);
                }
            }
        }
        for (int i = 0; i < MAX_CLIENTS; i++) {
            struct client *c = &sched.clients[i];
            if (c->used && c->fd >= 0) {
                watch_fd(c->fd, &rfds, &max_fd);
                if (outbox_waiting(&c->out) > 0) {
                    watch_fd(c->fd, &wfds, &max_fd);
                }
            }
        }

        // wake up at least 4 times a second for the timers
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 250000;

        // sleep here until some socket is ready or the timeout passes
        int ready = select(max_fd + 1, &rfds, &wfds, NULL, &tv);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("select");
            break;
        }

        if (ready > 0) {
            // a worker or client is looking for us
            if (FD_ISSET(sched.udp_fd, &rfds)) {
                answer_discovery(sched.udp_fd, sched.port);
            }

            // someone new is connecting
            if (FD_ISSET(sched.listen_fd, &rfds)) {
                accept_connection();
            }

            // new connections that sent their first packet
            for (int i = 0; i < MAX_NEW_CONNS; i++) {
                int fd = new_conns[i];
                if (fd >= 0 && FD_ISSET(fd, &rfds)) {
                    new_conns[i] = -1;
                    // it becomes a worker or client now, don't read it again below this round
                    FD_CLR(fd, &rfds);
                    handle_first_packet(fd);
                }
            }

            // one message from each worker that has something for us
            for (int i = 0; i < MAX_WORKERS; i++) {
                struct worker *w = &sched.workers[i];
                if (w->used && w->fd >= 0 && FD_ISSET(w->fd, &rfds)) {
                    read_from_worker(w);
                }
            }

            // one message from each client that has something for us
            for (int i = 0; i < MAX_CLIENTS; i++) {
                struct client *c = &sched.clients[i];
                if (c->used && c->fd >= 0 && FD_ISSET(c->fd, &rfds)) {
                    read_from_client(c);
                }
            }

            // send out replies, events and files that are waiting
            flush_outboxes(&wfds);
        }

        // a new second started, run the timers
        time_t now = time(NULL);
        if (now != last_tick) {
            last_tick = now;
            every_second();
        }
    }

    close(sched.udp_fd);
    close(sched.listen_fd);
    return 0;
}
