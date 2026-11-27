#include "worker.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>

// mac needs this for sysctlbyname
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

// all worker state lives here
struct worker_info me;

// set by the Ctrl+C handler, the main loop starts draining when it sees it
static volatile sig_atomic_t got_ctrl_c = 0;

// signal handlers should do as little as possible, so just set the flag
static void on_ctrl_c(int sig)
{
    (void)sig;
    got_ctrl_c = 1;
}

// how many cores and MB of ram this machine really has
static void read_hardware(int *cores, int *ram_mb)
{
    // cores that are online right now
    *cores = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (*cores <= 0) {
        *cores = 1;
    }

    unsigned long long bytes = 0;
#ifdef __APPLE__
    // mac: ask the kernel for total memory
    size_t len = sizeof(bytes);
    sysctlbyname("hw.memsize", &bytes, &len, NULL, 0);
#else
    // linux: number of pages times page size
    long pages = sysconf(_SC_PHYS_PAGES);
    long page_size = sysconf(_SC_PAGESIZE);
    if (pages > 0 && page_size > 0) {
        bytes = (unsigned long long)pages * (unsigned long long)page_size;
    }
#endif
    *ram_mb = (int)(bytes / (1024ULL * 1024ULL));
}

// stop taking new jobs, finish the current ones, then leave (spec 9)
static void start_draining(void)
{
    // typing drain twice does nothing new
    if (me.draining) {
        return;
    }
    me.draining = 1;
    log_line("[WORKER %d] Draining initiated locally.", me.id);
    // tell the scheduler so it stops sending us jobs
    if (me.fd >= 0) {
        send_packet(me.fd, MSG_WORKER_DRAIN, NULL, 0);
    }
}

// find the scheduler, connect and register, gives us a new worker id
static int connect_to_scheduler(void)
{
    char ip[64];
    int port = 0;

    // discovery first, the command line address is only a fallback (spec 2C)
    log_line("[WORKER] Looking for scheduler via UDP discovery (port %d)...", me.discovery_port);
    if (discover_scheduler(me.discovery_port, ip, sizeof(ip), &port) == 0) {
        log_line("[WORKER] Scheduler found at %s:%d.", ip, port);
    } else if (me.has_fallback) {
        strcpy(ip, me.fallback_ip);
        port = me.fallback_port;
        log_line("[WORKER] No discovery reply, using fallback %s:%d.", ip, port);
    } else {
        log_line("[WORKER] Error: UDP discovery failed and no fallback address was given.");
        return -1;
    }

    log_line("[WORKER] Connecting to scheduler at %s:%d...", ip, port);
    int fd = connect_tcp(ip, port);
    if (fd < 0) {
        log_line("[WORKER] Error: could not connect to scheduler at %s:%d.", ip, port);
        return -1;
    }

    // first message: what we offer
    struct msg_worker_register reg;
    reg.cores = me.total_cores;
    reg.ram_mb = me.total_ram_mb;
    reg.gpu = me.total_gpu;
    if (send_packet(fd, MSG_WORKER_REGISTER, &reg, sizeof(reg)) < 0) {
        close(fd);
        return -1;
    }

    // wait for our id
    struct packet_header hdr;
    struct msg_worker_reg_ack ack;
    if (recv_header(fd, &hdr) < 0 || hdr.type != MSG_WORKER_REG_ACK ||
        read_body(fd, &hdr, &ack, sizeof(ack)) < 0) {
        log_line("[WORKER] Error: scheduler did not accept the registration.");
        close(fd);
        return -1;
    }

    // from now on our logs say [WORKER <id>]
    me.fd = fd;
    me.id = ack.worker_id;
    log_line("[WORKER %d] Registered successfully. ID: %d. Capacity: %d Cores, %dMB RAM, %d GPU.",
             me.id, me.id, me.total_cores, me.total_ram_mb, me.total_gpu);
    log_line("[WORKER %d] Heartbeat active. Waiting for jobs...", me.id);

    // tell the scheduler what is already in our cache folder (spec 13)
    send_cache_list();
    return 0;
}

// connection dropped: kill our jobs and keep trying until we are back in (spec 2B)
static int reconnect(void)
{
    close(me.fd);
    me.fd = -1;
    // the scheduler will rescue these jobs, so they must not keep running here
    kill_all_jobs();
    // half received files and checkpoints are useless now
    forget_partial_downloads();

    // a draining worker was leaving anyway
    if (me.draining) {
        return -1;
    }

    log_line("[WORKER %d] Lost connection to scheduler. Reconnecting...", me.id);
    // keep trying every 2 seconds, the scheduler may just be restarting
    while (connect_to_scheduler() < 0) {
        if (got_ctrl_c) {
            return -1;
        }
        log_line("[WORKER] Reconnect failed, trying again in 2 seconds...");
        sleep(2);
        if (got_ctrl_c) {
            return -1;
        }
    }
    return 0;
}

// handle one message from the scheduler, -1 means the connection broke
static int read_from_scheduler(void)
{
    struct packet_header hdr;
    if (recv_header(me.fd, &hdr) < 0) {
        return -1;
    }

    if (hdr.type == MSG_SCHED_BINARY_CHUNK) {
        // a piece of a program file
        on_file_chunk(&hdr);
    } else if (hdr.type == MSG_SCHED_CKPT_DATA) {
        // checkpoint for the job that is about to be assigned
        on_checkpoint_data(&hdr);
    } else if (hdr.type == MSG_SCHED_EXEC_CACHED) {
        // just a heads up, the assign message right after has everything we need
        struct msg_exec_cached ec;
        if (read_body(me.fd, &hdr, &ec, sizeof(ec)) < 0) {
            return -1;
        }
    } else if (hdr.type == MSG_SCHED_ASSIGN_JOB) {
        // run a new job
        struct msg_assign_job a;
        if (read_body(me.fd, &hdr, &a, sizeof(a)) < 0) {
            return -1;
        }
        // make sure every string ends before we copy it around
        a.binary[PATH_LEN - 1] = '\0';
        a.args[PATH_LEN - 1] = '\0';
        a.exec_name[FILE_LEN - 1] = '\0';
        a.hash[HASH_LEN - 1] = '\0';
        start_job(&a);
    } else if (hdr.type == MSG_SCHED_STOP_JOB) {
        // cancel, preempt or migrate
        struct msg_stop_job stop;
        if (read_body(me.fd, &hdr, &stop, sizeof(stop)) < 0) {
            return -1;
        }
        stop_job(stop.job_id, stop.reason);
    } else {
        // unknown message, skip its body so the next header lines up
        if (skip_bytes(me.fd, hdr.length) < 0) {
            return -1;
        }
    }
    return 0;
}

// worker> drain typed on stdin
static void read_stdin(int *stdin_open)
{
    char line[128];
    // stdin closed (ctrl+d or a pipe ended), stop watching it
    if (fgets(line, sizeof(line), stdin) == NULL) {
        *stdin_open = 0;
        return;
    }
    // cut off the newline
    line[strcspn(line, "\r\n")] = '\0';
    if (strcmp(line, "drain") == 0) {
        start_draining();
    }
}

// printed when the command line is wrong
static void print_usage(const char *prog)
{
    fprintf(stderr, "Usage: %s [<scheduler_ip> <scheduler_port>] -cores <num> -ram <MB> [-gpu <num>] [-discovery-port <port>]\n", prog);
}

int main(int argc, char **argv)
{
    // writing to a closed socket shouldn't kill us, send() just returns an error
    signal(SIGPIPE, SIG_IGN);

    // Ctrl+C means drain, same as typing drain
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_ctrl_c;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);

    // no stdio buffering on stdin, otherwise select() can miss lines that are already read
    setvbuf(stdin, NULL, _IONBF, 0);

    me.fd = -1;
    me.discovery_port = DEFAULT_DISCOVERY_PORT;
    // -1 means "not given", gpu defaults to 0
    int cores = -1;
    int ram_mb = -1;
    int gpu = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-cores") == 0 && i + 1 < argc) {
            cores = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-ram") == 0 && i + 1 < argc) {
            ram_mb = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-gpu") == 0 && i + 1 < argc) {
            gpu = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-discovery-port") == 0 && i + 1 < argc) {
            me.discovery_port = atoi(argv[++i]);
        } else if (!me.has_fallback && argv[i][0] != '-' && i + 1 < argc) {
            // first two plain words are the fallback ip and port
            me.has_fallback = 1;
            snprintf(me.fallback_ip, sizeof(me.fallback_ip), "%s", argv[i]);
            me.fallback_port = atoi(argv[++i]);
        } else {
            print_usage(argv[0]);
            return 1;
        }
    }

    // cores and ram are required
    if (cores <= 0 || ram_mb <= 0 || gpu < 0) {
        fprintf(stderr, "Error: -cores <num> and -ram <MB> are required positive numbers.\n");
        print_usage(argv[0]);
        return 1;
    }

    // don't advertise more than the machine has (spec 2B), gpu is just a counter
    int hw_cores = 1;
    int hw_ram = 1;
    read_hardware(&hw_cores, &hw_ram);
    if (cores > hw_cores) {
        log_line("[WORKER] Warning: clamping requested cores (%d) to hardware limit (%d).", cores, hw_cores);
        cores = hw_cores;
    }
    if (hw_ram > 0 && ram_mb > hw_ram) {
        log_line("[WORKER] Warning: clamping requested RAM (%dMB) to hardware limit (%dMB).", ram_mb, hw_ram);
        ram_mb = hw_ram;
    }
    me.total_cores = cores;
    me.total_ram_mb = ram_mb;
    me.total_gpu = gpu;

    // only root can switch jobs to the nobody user (spec 5A)
    me.is_root = (geteuid() == 0);
    if (!me.is_root) {
        log_line("[WORKER] Warning: not running as root (sudo). Jobs will run without privilege-dropping to 'nobody'.");
    }

    setup_cache();

    // at startup, give up if we can't find the scheduler
    if (connect_to_scheduler() < 0) {
        return 1;
    }

    int stdin_open = 1;
    // 0 so the first heartbeat goes out straight away
    time_t last_heartbeat = 0;
    long long last_check = 0;

    while (1) {
        // Ctrl+C was pressed since last time round
        if (got_ctrl_c) {
            got_ctrl_c = 0;
            start_draining();
        }

        // look at our jobs about 5 times a second (output, checkpoints, limits)
        if (now_ms() - last_check >= 200) {
            last_check = now_ms();
            check_jobs();
        }

        // draining and nothing left to finish, we can go
        if (me.draining && count_jobs() == 0) {
            log_line("[WORKER %d] Drain complete (0 active jobs). Exiting gracefully.", me.id);
            break;
        }

        // heartbeat every 2 seconds (spec 4C)
        if (time(NULL) - last_heartbeat >= HEARTBEAT_SEC) {
            last_heartbeat = time(NULL);
            send_heartbeat();
        }

        // wait for the scheduler or the keyboard
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(me.fd, &rfds);
        int max_fd = me.fd;
        if (stdin_open) {
            FD_SET(STDIN_FILENO, &rfds);
        }

        // wake up after 0.2 s anyway so the job checks and heartbeats keep running
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 200000;

        int ready = select(max_fd + 1, &rfds, NULL, NULL, &tv);
        if (ready < 0) {
            // a signal (like Ctrl+C) woke us up, that's fine
            if (errno == EINTR) {
                continue;
            }
            perror("select");
            break;
        }
        // timeout, nothing to read
        if (ready == 0) {
            continue;
        }

        if (stdin_open && FD_ISSET(STDIN_FILENO, &rfds)) {
            read_stdin(&stdin_open);
        }

        // a message from the scheduler, or the connection broke
        if (FD_ISSET(me.fd, &rfds) && read_from_scheduler() < 0) {
            if (reconnect() < 0) {
                break;
            }
            // new connection, send a heartbeat right away
            last_heartbeat = 0;
        }
    }

    // never leave jobs behind when we exit
    kill_all_jobs();
    if (me.fd >= 0) {
        close(me.fd);
    }
    return 0;
}