// each socket has an outbox so a slow reader or a big file can never freeze the scheduler
#include "scheduler.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

// make sure there is space for n more bytes
static int make_room(struct outbox *ob, size_t n)
{
    // already fits, nothing to do
    if (ob->used + n <= ob->size) {
        return 0;
    }

    // first slide the unsent bytes to the front, the sent ones are not needed
    if (ob->sent > 0) {
        memmove(ob->data, ob->data + ob->sent, ob->used - ob->sent);
        ob->used = ob->used - ob->sent;
        ob->sent = 0;
        if (ob->used + n <= ob->size) {
            return 0;
        }
    }

    // still not enough, grow the buffer (start at 4 KB, then keep doubling)
    size_t new_size = ob->size;
    if (new_size < 4096) {
        new_size = 4096;
    }
    while (new_size < ob->used + n) {
        new_size = new_size * 2;
    }

    // realloc keeps the old bytes and gives us the bigger space
    char *bigger = realloc(ob->data, new_size);
    if (bigger == NULL) {
        return -1;
    }
    ob->data = bigger;
    ob->size = new_size;
    return 0;
}

// add raw bytes to the end
static void add_bytes(struct outbox *ob, const void *bytes, size_t n)
{
    if (n == 0) {
        return;
    }
    // out of memory, losing the bytes is better than crashing the scheduler
    if (make_room(ob, n) < 0) {
        log_line("[SCHEDULER] Out of memory while queueing %zu bytes, dropping them", n);
        return;
    }
    memcpy(ob->data + ob->used, bytes, n);
    ob->used += n;
}

// queue one full packet (header + body)
void queue_packet(struct outbox *ob, int type, const void *data, int length)
{
    struct packet_header hdr;
    hdr.type = type;
    hdr.length = length;

    add_bytes(ob, &hdr, sizeof(hdr));
    if (length > 0) {
        add_bytes(ob, data, (size_t)length);
    }
}

// queue a text packet, '\0' included so the other side can print it directly
void queue_text(struct outbox *ob, int type, const char *text)
{
    queue_packet(ob, type, text, (int)strlen(text) + 1);
}

// write as much as the socket will take right now, -1 means the socket is broken
int flush_outbox(int fd, struct outbox *ob)
{
    while (ob->sent < ob->used) {
        // MSG_DONTWAIT means send never waits, it takes what fits and returns
        ssize_t n = send(fd, ob->data + ob->sent, ob->used - ob->sent, MSG_DONTWAIT);
        if (n > 0) {
            ob->sent += (size_t)n;
            continue;
        }
        // a signal interrupted us, try again
        if (n < 0 && errno == EINTR) {
            continue;
        }
        // socket is full for now, try again on the next loop
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return 0;
        }
        // any other error means the connection is broken
        return -1;
    }

    // everything went out, start fresh
    ob->used = 0;
    ob->sent = 0;

    // give back memory after a big binary transfer
    if (ob->size > 1024 * 1024) {
        free_outbox(ob);
    }
    return 0;
}

// how many bytes are still waiting to go out
size_t outbox_waiting(const struct outbox *ob)
{
    return ob->used - ob->sent;
}

// throw away everything and free the memory, used when a connection closes
void free_outbox(struct outbox *ob)
{
    free(ob->data);
    ob->data = NULL;
    ob->used = 0;
    ob->sent = 0;
    ob->size = 0;
}
