// tcp packet helpers and udp discovery, used by the scheduler, worker and client
#include "net_utils.h"
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

// keep calling send() until every byte is out, tcp may take only part of it each time
int send_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    size_t done = 0;

    while (done < len) {
        ssize_t n = send(fd, p + done, len - done, 0);
        // a signal interrupted us, just try again
        if (n < 0 && errno == EINTR) {
            continue;
        }
        // real error or the other side closed, give up
        if (n <= 0) {
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

// keep calling recv() until we have exactly len bytes, tcp can hand them over in pieces
int recv_all(int fd, void *buf, size_t len)
{
    char *p = buf;
    size_t done = 0;

    while (done < len) {
        ssize_t n = recv(fd, p + done, len - done, 0);
        // a signal interrupted us, just try again
        if (n < 0 && errno == EINTR) {
            continue;
        }
        // 0 means the other side closed the connection, negative is an error
        if (n <= 0) {
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

// send header and body in one go, two small sends make tcp wait ~40ms for an ack
int send_packet(int fd, int type, const void *data, int length)
{
    struct packet_header hdr;
    hdr.type = type;
    hdr.length = length;

    // one buffer big enough for header + body
    char *packet = malloc(sizeof(hdr) + (size_t)length);
    if (packet == NULL) {
        return -1;
    }
    memcpy(packet, &hdr, sizeof(hdr));
    if (length > 0) {
        memcpy(packet + sizeof(hdr), data, (size_t)length);
    }

    int result = send_all(fd, packet, sizeof(hdr) + (size_t)length);
    free(packet);
    return result;
}

// read a header, and refuse silly lengths so nobody can make us overflow
int recv_header(int fd, struct packet_header *hdr)
{
    if (recv_all(fd, hdr, sizeof(*hdr)) < 0) {
        return -1;
    }
    // a negative or huge length means the other side is broken, treat it as a disconnect
    if (hdr->length < 0 || hdr->length > MAX_PACKET_BYTES) {
        return -1;
    }
    return 0;
}

// read a fixed size body, fails if the sender used the wrong size
int read_body(int fd, const struct packet_header *hdr, void *buf, int size)
{
    // wrong size means a different struct, don't read it into ours
    if (hdr->length != size) {
        return -1;
    }
    return recv_all(fd, buf, (size_t)size);
}

// read a body of any size into new memory, caller frees it
char *read_body_alloc(int fd, const struct packet_header *hdr)
{
    // +1 so we can always put a '\0' at the end
    char *buf = malloc((size_t)hdr->length + 1);
    if (buf == NULL) {
        return NULL;
    }
    if (hdr->length > 0 && recv_all(fd, buf, (size_t)hdr->length) < 0) {
        free(buf);
        return NULL;
    }
    // handy when the body is text
    buf[hdr->length] = '\0';
    return buf;
}

// read and throw away a body we don't care about, a small buffer at a time
int skip_bytes(int fd, int length)
{
    char junk[4096];
    while (length > 0) {
        // never read more than our junk buffer holds
        int chunk = length;
        if (chunk > (int)sizeof(junk)) {
            chunk = (int)sizeof(junk);
        }
        if (recv_all(fd, junk, (size_t)chunk) < 0) {
            return -1;
        }
        length -= chunk;
    }
    return 0;
}

// 1 if bytes are already waiting in the socket, does not block
int socket_has_data(int fd)
{
    // MSG_PEEK looks without taking the byte, MSG_DONTWAIT returns at once if nothing is there
    char c;
    ssize_t n = recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
    return n > 0;
}

// tcp socket that listens on all interfaces
int make_tcp_server(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }

    // lets us restart the scheduler right away on the same port
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

    // 0.0.0.0:port, so other machines on the lan can reach us
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);

    // 64 is how many connections can wait to be accepted
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 64) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

// open a tcp connection to ip:port
int connect_tcp(const char *ip, int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);

    // turn "192.168.1.20" into the binary form the socket needs
    if (inet_pton(AF_INET, ip, &addr.sin_addr) <= 0) {
        close(fd);
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

// udp socket the scheduler listens on for discovery requests
int make_udp_server(int port)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }

    // so restarting the scheduler right away doesn't say "address already in use"
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on));
#endif

    // listen on every interface so broadcasts reach us
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

// someone asked where the scheduler is, tell them our tcp port
void answer_discovery(int udp_fd, int tcp_port)
{
    char buf[256];
    struct sockaddr_in from;
    socklen_t from_len = sizeof(from);

    // read the request and remember who sent it
    ssize_t n = recvfrom(udp_fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &from_len);
    if (n <= 0) {
        return;
    }
    buf[n] = '\0';

    // ignore random packets that aren't a discovery request
    if (strncmp(buf, DISCOVERY_REQUEST, strlen(DISCOVERY_REQUEST)) != 0) {
        return;
    }

    // reply straight back to the sender, they get our ip from the packet itself
    char reply[64];
    snprintf(reply, sizeof(reply), "%s %d", DISCOVERY_REPLY, tcp_port);
    sendto(udp_fd, reply, strlen(reply), 0, (struct sockaddr *)&from, from_len);
}

// wait up to 'seconds' for a reply on fd, fills ip and port if we got a good one
static int wait_for_reply(int fd, int seconds, char *ip_out, int ip_size, int *port_out)
{
    time_t give_up = time(NULL) + seconds;

    while (time(NULL) < give_up) {
        // wait until a packet arrives or time runs out
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);

        struct timeval tv;
        tv.tv_sec = give_up - time(NULL);
        tv.tv_usec = 0;

        int ready = select(fd + 1, &rfds, NULL, NULL, &tv);
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        // timed out or error
        if (ready <= 0) {
            return -1;
        }

        // read the packet and remember who sent it
        char buf[256];
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        ssize_t n = recvfrom(fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &from_len);
        if (n <= 0) {
            continue;
        }
        buf[n] = '\0';

        // ignore anything that isn't a scheduler reply
        size_t prefix = strlen(DISCOVERY_REPLY);
        if (strncmp(buf, DISCOVERY_REPLY, prefix) != 0) {
            continue;
        }
        // the port number comes right after the reply word
        int port = atoi(buf + prefix);
        if (port <= 0) {
            continue;
        }

        // the scheduler's address is whoever sent the reply
        inet_ntop(AF_INET, &from.sin_addr, ip_out, (socklen_t)ip_size);
        *port_out = port;
        return 0;
    }
    return -1;
}

// broadcast "where is the scheduler?" up to 3 times, 2 seconds each (spec 2C)
int discover_scheduler(int discovery_port, char *ip_out, int ip_size, int *port_out)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }

    // sockets need permission before they can send to a broadcast address
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));

    // broadcast address for the lan
    struct sockaddr_in broadcast;
    memset(&broadcast, 0, sizeof(broadcast));
    broadcast.sin_family = AF_INET;
    broadcast.sin_port = htons((uint16_t)discovery_port);
    broadcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);

    // also ask localhost, some machines don't loop broadcasts back to themselves
    struct sockaddr_in local;
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_port = htons((uint16_t)discovery_port);
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    for (int attempt = 0; attempt < DISCOVERY_RETRIES; attempt++) {
        // send the question to both addresses
        sendto(fd, DISCOVERY_REQUEST, strlen(DISCOVERY_REQUEST), 0,
               (struct sockaddr *)&broadcast, sizeof(broadcast));
        sendto(fd, DISCOVERY_REQUEST, strlen(DISCOVERY_REQUEST), 0,
               (struct sockaddr *)&local, sizeof(local));

        // got an answer, we're done
        if (wait_for_reply(fd, DISCOVERY_WAIT_SEC, ip_out, ip_size, port_out) == 0) {
            close(fd);
            return 0;
        }
    }

    // nobody answered, caller will use the fallback address if it has one
    close(fd);
    return -1;
}
