/*
 * BLAST receiver.
 *
 * The receiver has one UDP event loop and one disk-writer thread. The network
 * thread validates DATA packets and copies their records into a bounded queue;
 * the writer thread performs pwrite() calls. A record's bitmap bit is set only
 * after its complete write succeeds. Therefore the bitmap, not file length or
 * file holes, is the authoritative record-reception state.
 *
 * Phase 1 creates the output file and receive bitmap. Phase 2 answers each
 * IS_BLAST_OVER with a REC_MISS list derived from the bitmap. Phase 3 sends a
 * DISCONNECT_ACK and remains in a short linger state so duplicate control
 * packets can still be answered if an ACK or query was lost in the network.
 */
#include "blast_protocol.h"
#include <fcntl.h>
#include <pthread.h>
#include <ctype.h>

#define WRITE_QUEUE_CAP 256u

/* A queued record plus its 1-based file record number. */
struct write_task {
    uint32_t recno;
    uint16_t len;
    uint8_t data[MAX_RECORD_SIZE];
};

/* All state for the single active transfer handled by this receiver process. */
struct receiver_ctx {
    int fd;
    uint64_t xid, file_size;
    uint16_t record_size;
    uint32_t blast_m, total;
    uint8_t *bitmap;
    char output_path[512];
    char remote_name[MAX_FILENAME + 1u];
    struct sockaddr_in peer; /* Sender endpoint as observed by recvfrom(). */
    int active;

    pthread_t writer;
    pthread_mutex_t mu;
    pthread_cond_t not_empty, not_full, drained;
    struct write_task queue[WRITE_QUEUE_CAP];
    size_t qhead, qtail, qcount;
    int writer_busy, stop_writer;

    uint64_t unique_records, duplicate_records, write_errors;
};

/* The bitmap uses zero-based bit indices internally; wire record numbers are 1-based. */
static int bit_get(const uint8_t *b, uint32_t i) {
    return (b[i >> 3] >> (i & 7u)) & 1u;
}
static void bit_set(uint8_t *b, uint32_t i) {
    b[i >> 3] |= (uint8_t)(1u << (i & 7u));
}

/* Consumer thread: dequeue records, write them at their explicit file offsets,
 * and only then mark the corresponding record as received. */
static void *writer_main(void *arg) {
    struct receiver_ctx *c = arg;
    for (;;) {
        pthread_mutex_lock(&c->mu);
        while (c->qcount == 0 && !c->stop_writer)
            pthread_cond_wait(&c->not_empty, &c->mu);
        if (c->qcount == 0 && c->stop_writer) {
            pthread_mutex_unlock(&c->mu); break;
        }
        struct write_task task = c->queue[c->qhead];
        c->qhead = (c->qhead + 1) % WRITE_QUEUE_CAP;
        c->qcount--; c->writer_busy = 1;
        pthread_cond_signal(&c->not_full);
        pthread_mutex_unlock(&c->mu);

        off_t off = (off_t)((uint64_t)(task.recno - 1) * c->record_size);
        int ok = pwrite_full(c->fd, task.data, task.len, off) == 0;

        pthread_mutex_lock(&c->mu);
        if (ok) {
            uint32_t idx = task.recno - 1;
            if (!bit_get(c->bitmap, idx)) {
                bit_set(c->bitmap, idx); c->unique_records++;
            } else c->duplicate_records++;
        } else c->write_errors++;
        c->writer_busy = 0;
        if (c->qcount == 0) pthread_cond_broadcast(&c->drained);
        pthread_mutex_unlock(&c->mu);
    }
    return NULL;
}

/* Network thread: copy a validated record into the bounded disk-writer queue. */
static int enqueue_record(struct receiver_ctx *c, uint32_t recno,
                          const uint8_t *data, uint16_t len) {
    if (len > MAX_RECORD_SIZE) return -1;
    pthread_mutex_lock(&c->mu);
    while (c->qcount == WRITE_QUEUE_CAP)
        pthread_cond_wait(&c->not_full, &c->mu);
    struct write_task *t = &c->queue[c->qtail];
    t->recno = recno; t->len = len; memcpy(t->data, data, len);
    c->qtail = (c->qtail + 1) % WRITE_QUEUE_CAP;
    c->qcount++;
    pthread_cond_signal(&c->not_empty);
    pthread_mutex_unlock(&c->mu);
    return 0;
}

/* Wait until both the queue and the in-progress pwrite() are empty. */
static void drain_writes(struct receiver_ctx *c) {
    pthread_mutex_lock(&c->mu);
    while (c->qcount != 0 || c->writer_busy)
        pthread_cond_wait(&c->drained, &c->mu);
    pthread_mutex_unlock(&c->mu);
}

static int safe_filename(const char *s) {
    size_t n = strlen(s);
    if (n == 0 || n > MAX_FILENAME || strcmp(s, ".") == 0 || strcmp(s, "..") == 0)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!(isalnum((unsigned char)s[i]) || s[i] == '.' || s[i] == '_' || s[i] == '-'))
            return 0;
    return 1;
}

static int send_error(int sock, const struct sockaddr_in *to, uint64_t xid, uint16_t code) {
    uint8_t pkt[18]; make_common(pkt, PKT_ERROR, xid); put_u16(pkt + 16, code);
    return send_packet(sock, to, pkt, sizeof(pkt));
}

static int send_hdr_ack(int sock, const struct sockaddr_in *to,
                        const struct receiver_ctx *c, uint16_t status) {
    uint8_t pkt[24]; make_common(pkt, PKT_FILE_HDR_ACK, c->xid);
    put_u16(pkt + 16, status); put_u16(pkt + 18, c->record_size);
    put_u32(pkt + 20, c->blast_m);
    return send_packet(sock, to, pkt, sizeof(pkt));
}

/*
 * Allocate per-transfer state. ftruncate() establishes the final file length,
 * but it does NOT prove that records arrived: the bitmap starts entirely clear
 * and is the only authority used to decide which records are present.
 */
static int setup_file(struct receiver_ctx *c, const char *outdir,
                      uint64_t xid, uint64_t fsize, uint16_t rsize,
                      uint32_t blast_m, const char *name) {
    if (!safe_filename(name) || !(rsize == 256 || rsize == 512 || rsize == 1024) ||
        blast_m < 200 || blast_m > 10000) return -1;
    uint32_t total = total_records(fsize, rsize);
    if (fsize && total == 0) return -1;
    if (snprintf(c->output_path, sizeof(c->output_path), "%s/%s", outdir, name) >= (int)sizeof(c->output_path))
        return -1;
    c->fd = open(c->output_path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (c->fd < 0) { perror("open output"); return -1; }
    if (ftruncate(c->fd, (off_t)fsize) < 0) { perror("ftruncate"); close(c->fd); c->fd = -1; return -1; }
    size_t bitmap_bytes = ((size_t)total + 7u) / 8u;
    c->bitmap = calloc(bitmap_bytes ? bitmap_bytes : 1, 1);
    if (!c->bitmap) { perror("calloc bitmap"); close(c->fd); c->fd = -1; return -1; }
    c->xid = xid; c->file_size = fsize; c->record_size = rsize;
    c->blast_m = blast_m; c->total = total; c->active = 1;
    (void)snprintf(c->remote_name, sizeof(c->remote_name), "%s", name);
    fprintf(stderr, "Receiver accepted: %s bytes=%" PRIu64 " records=%u record_size=%u M=%u\n",
            c->output_path, fsize, total, rsize, blast_m);
    return 0;
}

/*
 * PHASE 1 (receiver): accept one FILE_HDR. A repeated identical header from
 * the same sender/transfer ID only repeats FILE_HDR_ACK; it must never reset
 * the file or bitmap because the original ACK may have been dropped.
 */
static int handle_file_hdr(int sock, struct receiver_ctx *c, const char *outdir,
                           const uint8_t *pkt, size_t n, const struct sockaddr_in *from) {
    if (n < 32) return send_error(sock, from, 0, 1);
    uint64_t xid = get_u64(pkt + 8), fsize = get_u64(pkt + 16);
    uint16_t rsize = get_u16(pkt + 24), name_len = get_u16(pkt + 30);
    uint32_t m = get_u32(pkt + 26);
    if (name_len == 0 || name_len > MAX_FILENAME || n != 32u + name_len)
        return send_error(sock, from, xid, 2);
    char name[MAX_FILENAME + 1]; memcpy(name, pkt + 32, name_len); name[name_len] = '\0';
    if (c->active) {
        int exact_duplicate = xid == c->xid &&
            same_ipv4_endpoint(from, &c->peer) &&
            fsize == c->file_size && rsize == c->record_size &&
            m == c->blast_m && strcmp(name, c->remote_name) == 0;
        if (exact_duplicate)
            return send_hdr_ack(sock, from, c, 0);
        return send_error(sock, from, xid, 3); /* one transfer at a time */
    }
    if (setup_file(c, outdir, xid, fsize, rsize, m, name) < 0) {
        fprintf(stderr, "Rejected invalid FILE_HDR\n");
        return send_error(sock, from, xid, 4);
    }
    c->peer = *from;
    return send_hdr_ack(sock, from, c, 0);
}

/* A blast must be the canonical M-sized interval (except the final blast). */
static int valid_blast_range(const struct receiver_ctx *c,
                             uint32_t first, uint32_t last) {
    if (first == 0 || first > last || last > c->total || c->blast_m == 0)
        return 0;
    if (((first - 1u) % c->blast_m) != 0) return 0;
    uint32_t expected_last = c->total - first + 1u > c->blast_m
                           ? first + c->blast_m - 1u : c->total;
    return last == expected_last;
}

/*
 * Parse a DATA datagram. Its layout is:
 *   common header (16), blast_start (4), blast_end (4), segment_count (2),
 *   reserved (2), payload_length (4), then segment descriptors (8 each),
 *   then record bytes concatenated in descriptor order.
 *
 * This receiver accepts multiple disjoint, ascending segments, but enforces
 * the handout's maximum of 16 records in one DATA packet.
 */
static int handle_data(struct receiver_ctx *c, const uint8_t *pkt, size_t n) {
    if (n < 40) return -1;
    uint32_t blast_start = get_u32(pkt + 16), blast_end = get_u32(pkt + 20);
    uint16_t nseg = get_u16(pkt + 24);
    uint32_t payload_len = get_u32(pkt + 28);
    if (get_u16(pkt + 26) != 0 ||
        !valid_blast_range(c, blast_start, blast_end) || nseg == 0 ||
        nseg > MAX_RECORDS_PER_PACKET)
        return -1;

    size_t desc_bytes = (size_t)nseg * DATA_SEGMENT_LEN;
    size_t payload_off = DATA_FIXED_LEN + desc_bytes;
    if (payload_off > n || payload_len != n - payload_off) return -1;

    uint64_t expected_payload = 0;
    uint32_t records_in_packet = 0;
    uint32_t previous_end = 0;
    for (uint16_t s = 0; s < nseg; s++) {
        uint32_t a = get_u32(pkt + DATA_FIXED_LEN + DATA_SEGMENT_LEN * s);
        uint32_t b = get_u32(pkt + DATA_FIXED_LEN + DATA_SEGMENT_LEN * s + 4u);
        if (a < blast_start || b > blast_end || a == 0 || a > b ||
            (s != 0 && a <= previous_end)) return -1;

        uint64_t segment_records = (uint64_t)b - a + 1u;
        records_in_packet += (uint32_t)segment_records;
        if (records_in_packet > MAX_RECORDS_PER_PACKET) return -1;

        /* Compute exact byte count, including a possibly short final record. */
        for (uint32_t r = a;; r++) {
            uint16_t len = record_length(c->file_size, c->record_size, r);
            if (len == 0) return -1;
            expected_payload += len;
            if (r == b) break;
        }
        previous_end = b;
    }
    if (expected_payload != payload_len) return -1;

    /* All structural checks pass; now enqueue each record in wire order. */
    size_t pos = payload_off;
    for (uint16_t s = 0; s < nseg; s++) {
        uint32_t a = get_u32(pkt + DATA_FIXED_LEN + DATA_SEGMENT_LEN * s);
        uint32_t b = get_u32(pkt + DATA_FIXED_LEN + DATA_SEGMENT_LEN * s + 4u);
        for (uint32_t r = a;; r++) {
            uint16_t rl = record_length(c->file_size, c->record_size, r);
            if (enqueue_record(c, r, pkt + pos, rl) < 0) return -1;
            pos += rl;
            if (r == b) break;
        }
    }
    return 0;
}

/*
 * PHASE 2 (receiver): wait for all earlier queued writes, then scan only the
 * requested inclusive record interval. Every maximal run of zero bits becomes
 * one (start,end) pair in REC_MISS. An empty list (count=0) means complete.
 */
static int send_missing(int sock, struct receiver_ctx *c,
                        const struct sockaddr_in *to, uint32_t first, uint32_t last) {
    if (first == 0 || first > last || last > c->total) return -1;
    drain_writes(c);
    uint8_t *pkt = malloc(MAX_UDP_PAYLOAD);
    if (!pkt) return -1;
    make_common(pkt, PKT_REC_MISS, c->xid);
    put_u32(pkt + 16, first); put_u32(pkt + 20, last);
    uint16_t nr = 0;
    size_t pos = REC_MISS_FIXED_LEN;
    pthread_mutex_lock(&c->mu);
    uint32_t i = first;
    while (i <= last) {
        if (bit_get(c->bitmap, i - 1)) { i++; continue; }
        uint32_t a = i;
        while (i <= last && !bit_get(c->bitmap, i - 1)) i++;
        uint32_t b = i - 1;
        if (pos + 8 > MAX_UDP_PAYLOAD) { pthread_mutex_unlock(&c->mu); free(pkt); return -1; }
        put_u32(pkt + pos, a); put_u32(pkt + pos + 4, b);
        pos += 8; nr++;
    }
    pthread_mutex_unlock(&c->mu);
    put_u16(pkt + 24, nr); put_u16(pkt + 26, 0);
    int rc = send_packet(sock, to, pkt, pos);
    free(pkt);
    return rc;
}

/* Check every bitmap bit. File length alone is not a completeness test. */
static int file_complete(struct receiver_ctx *c) {
    int complete = 1;
    pthread_mutex_lock(&c->mu);
    for (uint32_t i = 0; i < c->total; i++) {
        if (!bit_get(c->bitmap, i)) { complete = 0; break; }
    }
    pthread_mutex_unlock(&c->mu);
    return complete;
}

/*
 * PHASE 3 (receiver): after sending DISCONNECT_ACK, retain the transfer ID,
 * bitmap and socket for a bounded period. This lets the receiver answer a
 * delayed/retransmitted IS_BLAST_OVER with the same REC_MISS (normally empty)
 * and a duplicate DISCONNECT with another DISCONNECT_ACK.
 */
static void linger_loop(int sock, struct receiver_ctx *c) {
    time_t end = time(NULL) + LINGER_SECONDS;
    while (time(NULL) < end) {
        int ms = (int)((end - time(NULL)) * 1000);
        if (ms < 1) ms = 1;
        int pr = wait_readable(sock, ms);
        if (pr <= 0) continue;
        uint8_t pkt[MAX_UDP_PAYLOAD]; struct sockaddr_in from; socklen_t fl = sizeof(from);
        ssize_t n = recvfrom(sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&from, &fl);
        if (n < 0) { if (errno == EINTR) continue; break; }
        uint8_t type; uint64_t xid;
        if (!same_ipv4_endpoint(&from, &c->peer)) continue;
        if (parse_common(pkt, (size_t)n, &type, &xid) < 0 || xid != c->xid) continue;
        if (type == PKT_DISCONNECT) {
            uint8_t ack[COMMON_LEN]; make_common(ack, PKT_DISCONNECT_ACK, c->xid);
            (void)send_packet(sock, &from, ack, sizeof(ack));
        } else if (type == PKT_IS_BLAST_OVER && (size_t)n == IS_BLAST_OVER_LEN) {
            uint32_t a = get_u32(pkt + 16), b = get_u32(pkt + 20);
            if (valid_blast_range(c, a, b))
                (void)send_missing(sock, c, &from, a, b);
        }
    }
}

/* Entry point: bind UDP, run one transfer, linger, then release resources. */
int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "Usage: %s <bind-ip|0.0.0.0> <port> <output-directory>\n", argv[0]); return 2;
    }
    struct stat ds;
    if (stat(argv[3], &ds) < 0 || !S_ISDIR(ds.st_mode)) {
        fprintf(stderr, "Output directory does not exist: %s\n", argv[3]); return 2;
    }
    struct sockaddr_in bind_addr;
    if (resolve_ipv4(argv[1], argv[2], &bind_addr, 1) < 0) return 1;
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) { perror("socket"); return 1; }
    int rcvbuf = 4 * 1024 * 1024;
    (void)setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) { perror("bind"); close(sock); return 1; }

    struct receiver_ctx c; memset(&c, 0, sizeof(c)); c.fd = -1;
    pthread_mutex_init(&c.mu, NULL); pthread_cond_init(&c.not_empty, NULL);
    pthread_cond_init(&c.not_full, NULL); pthread_cond_init(&c.drained, NULL);
    int thread_rc = pthread_create(&c.writer, NULL, writer_main, &c);
    if (thread_rc != 0) {
        fprintf(stderr, "pthread_create(writer): %s\n", strerror(thread_rc));
        close(sock);
        return 1;
    }
    fprintf(stderr, "BLAST receiver listening on %s:%s, output=%s\n", argv[1], argv[2], argv[3]);

    int done = 0;
    while (!done) {
        uint8_t pkt[MAX_UDP_PAYLOAD]; struct sockaddr_in from; socklen_t fl = sizeof(from);
        ssize_t n = recvfrom(sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&from, &fl);
        if (n < 0) { if (errno == EINTR) continue; perror("recvfrom"); break; }
        uint8_t type; uint64_t xid;
        if (parse_common(pkt, (size_t)n, &type, &xid) < 0) continue;
        if (type == PKT_FILE_HDR) {
            (void)handle_file_hdr(sock, &c, argv[3], pkt, (size_t)n, &from);
            continue;
        }
        if (!c.active || xid != c.xid || !same_ipv4_endpoint(&from, &c.peer))
            continue;
        if (type == PKT_DATA) {
            if (handle_data(&c, pkt, (size_t)n) < 0)
                fprintf(stderr, "Discarded malformed DATA packet\n");
        } else if (type == PKT_IS_BLAST_OVER && (size_t)n == IS_BLAST_OVER_LEN) {
            uint32_t a = get_u32(pkt + 16), b = get_u32(pkt + 20);
            if (!valid_blast_range(&c, a, b)) continue;
            if (send_missing(sock, &c, &from, a, b) < 0)
                fprintf(stderr, "Could not construct REC_MISS\n");
        } else if (type == PKT_DISCONNECT && (size_t)n == DISCONNECT_LEN) {
            drain_writes(&c);
            if (file_complete(&c)) {
                if (fsync(c.fd) < 0) {
                    perror("fsync output file");
                    continue; /* Do not confirm durable completion on fsync failure. */
                }
                uint8_t ack[COMMON_LEN]; make_common(ack, PKT_DISCONNECT_ACK, c.xid);
                (void)send_packet(sock, &from, ack, sizeof(ack));
                fprintf(stderr, "Transfer complete: unique_records=%" PRIu64 " duplicate_records=%" PRIu64 " write_errors=%" PRIu64 "\n",
                        c.unique_records, c.duplicate_records, c.write_errors);
                linger_loop(sock, &c);
                done = 1;
            } else {
                fprintf(stderr, "DISCONNECT received before all records were present; refusing completion\n");
                (void)send_error(sock, &from, c.xid, 5);
            }
        }
    }

    drain_writes(&c);
    pthread_mutex_lock(&c.mu); c.stop_writer = 1; pthread_cond_signal(&c.not_empty); pthread_mutex_unlock(&c.mu);
    pthread_join(c.writer, NULL);
    if (c.fd >= 0) close(c.fd);
    free(c.bitmap); close(sock);
    pthread_cond_destroy(&c.not_empty); pthread_cond_destroy(&c.not_full);
    pthread_cond_destroy(&c.drained); pthread_mutex_destroy(&c.mu);
    return 0;
}
