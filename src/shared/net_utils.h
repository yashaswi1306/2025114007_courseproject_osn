// helpers shared by all three programs: logging, sending packets, discovery and sha1
#ifndef NET_UTILS_H
#define NET_UTILS_H

#include "cluster_protocol.h"
#include <stddef.h>
#include <sys/stat.h>

// log_utils.c
void log_line(const char *fmt, ...);                       // print a [HH:MM:SS] line to stdout
void append_text(char *buf, size_t size, const char *fmt, ...);  // printf onto the end of buf safely
const char *job_state_name(int state);                     // JOB_QUEUED -> "QUEUED"
const char *worker_state_name(int state);                  // WORKER_ALIVE -> "ALIVE"
const char *file_name_part(const char *path);              // "./a/b" -> "b"
long long file_mtime_ns(const struct stat *st);            // modified time in nanoseconds
long long now_ms(void);                                    // current time in milliseconds

// net_utils.c, sending and reading packets
int send_all(int fd, const void *buf, size_t len);         // send every byte or fail
int recv_all(int fd, void *buf, size_t len);               // read exactly len bytes or fail
int send_packet(int fd, int type, const void *data, int length);  // header + body
int recv_header(int fd, struct packet_header *hdr);        // read and sanity check a header
int read_body(int fd, const struct packet_header *hdr, void *buf, int size);  // fixed size body
char *read_body_alloc(int fd, const struct packet_header *hdr);  // any size body, malloc'd
int skip_bytes(int fd, int length);                        // read and throw away a body
int socket_has_data(int fd);                               // 1 if bytes are waiting, never blocks

// net_utils.c, sockets and discovery
int make_tcp_server(int port);                             // listening tcp socket
int connect_tcp(const char *ip, int port);                 // connect to ip:port
int make_udp_server(int port);                             // udp socket for discovery requests
void answer_discovery(int udp_fd, int tcp_port);           // reply to one discovery request
int discover_scheduler(int discovery_port, char *ip_out, int ip_size, int *port_out);  // find the scheduler

// sha1.c
int sha1_file(const char *path, char *hash_out, int *size_out);  // hash a whole file

#endif
