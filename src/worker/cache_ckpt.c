#include "worker.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// pick the cache folder and size limit, both can come from env vars (spec 13)
void setup_cache(void)
{
    // OSN_CACHE_DIR lets two workers on one machine use different folders
    const char *dir = getenv("OSN_CACHE_DIR");
    if (dir != NULL && dir[0] != '\0') {
        snprintf(me.cache_dir, sizeof(me.cache_dir), "%s", dir);
    } else {
        strcpy(me.cache_dir, "cache");
    }
    // fails harmlessly if it already exists
    mkdir(me.cache_dir, 0755);

    // OSN_CACHE_SIZE_MB can be small (like 2) for testing eviction
    double mb = DEFAULT_CACHE_MB;
    const char *limit = getenv("OSN_CACHE_SIZE_MB");
    if (limit != NULL && atof(limit) > 0) {
        mb = atof(limit);
    }
    me.cache_limit = (long long)(mb * 1024 * 1024);
}

// cached files are named "<name>-<sha1>", pull the hash off the end
static int hash_from_name(const char *name, char *hash_out)
{
    // the hash is everything after the last dash, and must be exactly 40 chars
    const char *dash = strrchr(name, '-');
    if (dash == NULL || strlen(dash + 1) != 40) {
        return -1;
    }
    strcpy(hash_out, dash + 1);
    return 0;
}

// full path of the cached file with this hash, -1 if we don't have it
int find_cached_file(const char *hash, char *path_out, size_t path_size)
{
    DIR *d = opendir(me.cache_dir);
    if (d == NULL) {
        return -1;
    }

    // look at every file in the cache folder
    int found = -1;
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        char file_hash[HASH_LEN];
        if (hash_from_name(entry->d_name, file_hash) == 0 && strcmp(file_hash, hash) == 0) {
            snprintf(path_out, path_size, "%s/%s", me.cache_dir, entry->d_name);
            found = 0;
            break;
        }
    }
    closedir(d);
    return found;
}

// a running job is using this program right now
static int hash_in_use(const char *hash)
{
    for (int i = 0; i < MAX_WORKER_JOBS; i++) {
        if (me.jobs[i].used && strcmp(me.jobs[i].hash, hash) == 0) {
            return 1;
        }
    }
    return 0;
}

// delete least recently used programs until the cache fits its limit (spec 13)
static void shrink_cache(const char *keep_hash)
{
    // each round deletes one file, stop once we fit
    while (1) {
        DIR *d = opendir(me.cache_dir);
        if (d == NULL) {
            return;
        }

        // add up the cache size and find the oldest file we're allowed to delete
        long long total = 0;
        long long oldest_time = 0;
        char oldest_path[BIG_PATH] = "";
        char oldest_hash[HASH_LEN] = "";

        struct dirent *entry;
        while ((entry = readdir(d)) != NULL) {
            // skip anything that isn't a cached program (like ., .. or temp files)
            char hash[HASH_LEN];
            if (hash_from_name(entry->d_name, hash) < 0) {
                continue;
            }
            char path[BIG_PATH];
            snprintf(path, sizeof(path), "%s/%s", me.cache_dir, entry->d_name);
            struct stat st;
            if (stat(path, &st) != 0) {
                continue;
            }
            total += st.st_size;

            // never delete the file we just got or one a job is running
            if (strcmp(hash, keep_hash) == 0 || hash_in_use(hash)) {
                continue;
            }
            // we touch files when a job starts, so oldest time = least recently used
            long long t = file_mtime_ns(&st);
            if (oldest_path[0] == '\0' || t < oldest_time) {
                oldest_time = t;
                snprintf(oldest_path, sizeof(oldest_path), "%s", path);
                strcpy(oldest_hash, hash);
            }
        }
        closedir(d);

        // fits now, or nothing left that we may delete
        if (total <= me.cache_limit || oldest_path[0] == '\0') {
            return;
        }
        unlink(oldest_path);
        log_line("[WORKER %d] Cache over limit, evicted least recently used %.8s...", me.id, oldest_hash);
    }
}

// tell the scheduler which programs we have (after connecting and after any change)
void send_cache_list(void)
{
    struct msg_worker_cache_list list;
    memset(&list, 0, sizeof(list));

    // every "<name>-<sha1>" file in the folder goes in the list
    DIR *d = opendir(me.cache_dir);
    if (d != NULL) {
        struct dirent *entry;
        while ((entry = readdir(d)) != NULL && list.count < MAX_CACHED_FILES) {
            if (hash_from_name(entry->d_name, list.hashes[list.count]) == 0) {
                list.count++;
            }
        }
        closedir(d);
    }

    send_packet(me.fd, MSG_WORKER_CACHE_LIST, &list, sizeof(list));
}

// drop a half downloaded file, used when the connection breaks
void forget_partial_downloads(void)
{
    if (me.file.fp != NULL) {
        fclose(me.file.fp);
        me.file.fp = NULL;
        unlink(me.file.tmp_path);
    }
    me.file.active = 0;

    // a checkpoint waiting for a job that will never be assigned now
    free(me.ckpt.data);
    me.ckpt.data = NULL;
    me.ckpt.valid = 0;
}

// the file is all here, check the hash and move it into the cache
static void file_finished(void)
{
    fclose(me.file.fp);
    me.file.fp = NULL;
    me.file.active = 0;

    // hash what we received, it must match what the scheduler said
    char check[HASH_LEN];
    if (sha1_file(me.file.tmp_path, check, NULL) < 0 || strcmp(check, me.file.hash) != 0) {
        log_line("[WORKER %d] Received file %s is broken (hash mismatch), deleting it", me.id, me.file.name);
        unlink(me.file.tmp_path);
        return;
    }

    // rename the temp file to its real cache name "<name>-<sha1>"
    char final_path[BIG_PATH];
    snprintf(final_path, sizeof(final_path), "%s/%s-%s", me.cache_dir, me.file.name, me.file.hash);
    chmod(me.file.tmp_path, 0755);
    rename(me.file.tmp_path, final_path);
    log_line("[WORKER %d] Cached %s (%d bytes, sha1 %.8s...)", me.id, me.file.name, me.file.total_size, me.file.hash);

    // make room if we're over the limit, then report what we have now
    shrink_cache(me.file.hash);
    send_cache_list();
}

// one piece of a program file from the scheduler
void on_file_chunk(const struct packet_header *hdr)
{
    // body is the meta header followed by file bytes
    char *body = read_body_alloc(me.fd, hdr);
    if (body == NULL) {
        return;
    }
    if (hdr->length < (int)sizeof(struct msg_binary_meta)) {
        free(body);
        return;
    }

    struct msg_binary_meta meta;
    memcpy(&meta, body, sizeof(meta));
    // make sure the strings end before we use them in paths
    meta.exec_name[FILE_LEN - 1] = '\0';
    meta.hash[HASH_LEN - 1] = '\0';
    int data_len = hdr->length - (int)sizeof(meta);

    // offset 0 means a new file is starting
    if (meta.offset == 0) {
        // close any old half file first
        if (me.file.fp != NULL) {
            fclose(me.file.fp);
        }
        me.file.active = 1;
        strcpy(me.file.name, meta.exec_name);
        strcpy(me.file.hash, meta.hash);
        // write to a hidden temp name so a half file never looks like a cached one
        snprintf(me.file.tmp_path, sizeof(me.file.tmp_path), "%s/.tmp_%d_%s",
                 me.cache_dir, (int)getpid(), meta.hash);
        me.file.fp = fopen(me.file.tmp_path, "wb");
        me.file.total_size = meta.total_size;
        me.file.received = 0;
    }

    // add this piece to the temp file
    if (me.file.active && me.file.fp != NULL && data_len > 0) {
        fwrite(body + sizeof(meta), 1, (size_t)data_len, me.file.fp);
        me.file.received += data_len;
    }
    free(body);

    // got every byte, finish it off
    if (me.file.active && me.file.fp != NULL && me.file.received >= me.file.total_size) {
        file_finished();
    }
}

// the scheduler sent a saved checkpoint, keep it until the job starts
void on_checkpoint_data(const struct packet_header *hdr)
{
    // body is a small header followed by the checkpoint bytes
    char *body = read_body_alloc(me.fd, hdr);
    if (body == NULL) {
        return;
    }
    if (hdr->length < (int)sizeof(struct msg_ckpt_header)) {
        free(body);
        return;
    }

    struct msg_ckpt_header ch;
    memcpy(&ch, body, sizeof(ch));
    int len = hdr->length - (int)sizeof(ch);
    // slide the data to the front and keep the same buffer
    memmove(body, body + sizeof(ch), (size_t)len);

    // start_job() writes this into the job folder before forking
    free(me.ckpt.data);
    me.ckpt.valid = 1;
    me.ckpt.job_id = ch.job_id;
    me.ckpt.data = body;
    me.ckpt.len = len;
}

// if the job wrote a new $OSN_CHECKPOINT_DIR/state, send it to the scheduler (spec 14)
void check_checkpoint(struct running_job *job)
{
    char path[BIG_PATH];
    snprintf(path, sizeof(path), "%s/state", job->ckpt_dir);

    // no checkpoint file yet, or it's empty
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0) {
        return;
    }

    // same time, size and file as last time means nothing new
    long long mtime = file_mtime_ns(&st);
    if (mtime == job->ckpt_mtime && st.st_size == job->ckpt_size && (long long)st.st_ino == job->ckpt_inode) {
        return;
    }

    // too big to send, remember it anyway so we only complain once
    if (st.st_size > MAX_CKPT_BYTES) {
        log_line("[WORKER %d] Job %d checkpoint is too big (%lld bytes), not sending it",
                 me.id, job->job_id, (long long)st.st_size);
        job->ckpt_mtime = mtime;
        job->ckpt_size = st.st_size;
        job->ckpt_inode = (long long)st.st_ino;
        return;
    }

    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return;
    }

    // read the file straight into the packet, right after the header
    int len = (int)st.st_size;
    char *packet = malloc(sizeof(struct msg_ckpt_header) + (size_t)len);
    if (packet == NULL) {
        fclose(fp);
        return;
    }
    size_t got = fread(packet + sizeof(struct msg_ckpt_header), 1, (size_t)len, fp);
    fclose(fp);

    // only send if we read the whole thing, otherwise try again next time
    if ((int)got == len) {
        struct msg_ckpt_header ch;
        ch.job_id = job->job_id;
        ch.data_len = len;
        memcpy(packet, &ch, sizeof(ch));
        send_packet(me.fd, MSG_WORKER_CHECKPOINT, packet, (int)sizeof(ch) + len);

        // remember what we sent so we only send it once
        job->ckpt_mtime = mtime;
        job->ckpt_size = st.st_size;
        job->ckpt_inode = (long long)st.st_ino;
    }
    free(packet);
}