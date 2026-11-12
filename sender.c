/*
 * BLAST sender.
 *
 * High-level algorithm:
 *   Phase 1: send FILE_HDR until a matching FILE_HDR_ACK arrives.
 *   Phase 2: for each [blast_start, blast_end], send the records, send
 *            IS_BLAST_OVER, and selectively retransmit every interval in
 *            REC_MISS until that list is empty.
 *   Phase 3: send DISCONNECT until DISCONNECT_ACK arrives.
 *
 * The sender deliberately uses UDP, not TCP. Reliability is implemented at
 * the BLAST protocol level for the two control exchanges and by selective
 * record repair in Phase 2. A pthread producer reads file records ahead into
 * a bounded queue while the main sender thread constructs and sends datagrams.
 */
#include "blast_protocol.h"
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>

#define READ_QUEUE_CAP 64u

/* One complete file record waiting to be packed into a DATA datagram. */
struct read_task {
    uint32_t recno;
    uint16_t len;
    uint8_t data[MAX_RECORD_SIZE];
};

/*
 * Bounded producer/consumer queue. The reader thread owns pread(); the sender
 * thread owns sendto(). This overlaps disk reads with network transmission
 * without requiring either thread to share a mutable file offset.
 */
struct read_queue {
    int fd;
    uint64_t file_size;
    uint16_t record_size;
    uint32_t first, last;
    struct read_task tasks[READ_QUEUE_CAP];
    size_t head, tail, count;
    int done, error, stop;
    pthread_mutex_t mu;
    pthread_cond_t not_empty, not_full;
};

/* Read [first,last] in order and publish records to the bounded queue. */
static void *reader_main(void *arg) {
    struct read_queue *q = arg;
    for (uint32_t r = q->first; r <= q->last; r++) {
        struct read_task task;
        task.recno = r; task.len = record_length(q->file_size, q->record_size, r);
        off_t off = (off_t)((uint64_t)(r - 1) * q->record_size);
        if (pread_full(q->fd, task.data, task.len, off) < 0) {
            pthread_mutex_lock(&q->mu); q->error = 1; q->done = 1;
            pthread_cond_broadcast(&q->not_empty); pthread_mutex_unlock(&q->mu);
            return NULL;
        }
        pthread_mutex_lock(&q->mu);
        while (q->count == READ_QUEUE_CAP && !q->stop)
            pthread_cond_wait(&q->not_full, &q->mu);
        if (q->stop) { pthread_mutex_unlock(&q->mu); return NULL; }
        q->tasks[q->tail] = task;
        q->tail = (q->tail + 1) % READ_QUEUE_CAP; q->count++;
        pthread_cond_signal(&q->not_empty);
        pthread_mutex_unlock(&q->mu);
    }
    pthread_mutex_lock(&q->mu); q->done = 1;
    pthread_cond_broadcast(&q->not_empty); pthread_mutex_unlock(&q->mu);
    return NULL;
}

/* Consumer side: wait until a record is ready or the producer has finished. */
static int read_queue_pop(struct read_queue *q, struct read_task *out) {
    pthread_mutex_lock(&q->mu);
    while (q->count == 0 && !q->done) pthread_cond_wait(&q->not_empty, &q->mu);
    if (q->count == 0) { int err = q->error; pthread_mutex_unlock(&q->mu); return err ? -2 : -1; }
    *out = q->tasks[q->head];
    q->head = (q->head + 1) % READ_QUEUE_CAP; q->count--;
    pthread_cond_signal(&q->not_full); pthread_mutex_unlock(&q->mu);
    return 0;
}

static void read_queue_destroy(struct read_queue *q) {
    pthread_cond_destroy(&q->not_empty); pthread_cond_destroy(&q->not_full);
    pthread_mutex_destroy(&q->mu);
}

/* Counters distinguish useful file payload from retransmission/control cost. */
struct stats {
    uint64_t initial_packets, repair_packets, control_packets;
    uint64_t initial_payload_bytes, repair_payload_bytes, wire_bytes;
    uint64_t control_retries;
};

/* Send one control datagram and account for its wire bytes. */
static int send_counted(int sock, const struct sockaddr_in *dst,
                        const uint8_t *buf, size_t len, struct stats *st,
                        int control) {
    if (send_packet(sock, dst, buf, len) < 0) { perror("sendto"); return -1; }
    st->wire_bytes += len;
    if (control) st->control_packets++;
    return 0;
}

/*
 * PHASE 1 (sender): announce the file and the agreed record/blast sizes.
 * The receiver must be able to process a duplicate FILE_HDR idempotently:
 * if the ACK was lost, retransmitting this exact header must not truncate the
 * partially received file or clear the receiver's bitmap.
 */
static int send_file_header(int sock, const struct sockaddr_in *dst,
                            uint64_t xid, uint64_t fsize, uint16_t rsize,
                            uint32_t blast_m, const char *remote_name,
                            struct stats *st) {
    size_t name_len = strlen(remote_name);
    if (name_len == 0 || name_len > MAX_FILENAME || 32 + name_len > DEFAULT_DGRAM_LIMIT) {
        fprintf(stderr, "Invalid remote filename length\n"); return -1;
    }
    uint8_t pkt[COMMON_LEN + 16 + MAX_FILENAME];
    make_common(pkt, PKT_FILE_HDR, xid);
    put_u64(pkt + 16, fsize);
    put_u16(pkt + 24, rsize);
    put_u32(pkt + 26, blast_m);
    put_u16(pkt + 30, (uint16_t)name_len);
    memcpy(pkt + 32, remote_name, name_len);
    size_t len = 32 + name_len;

    for (int attempt = 0; attempt <= MAX_RETRIES; attempt++) {
        if (send_counted(sock, dst, pkt, len, st, 1) < 0) return -1;
        if (attempt) st->control_retries++;
        int pr = wait_readable(sock, ACK_TIMEOUT_MS);
        if (pr < 0) { perror("poll"); return -1; }
        if (pr == 0) continue;
        uint8_t rx[MAX_UDP_PAYLOAD]; struct sockaddr_in from; socklen_t fl = sizeof(from);
        ssize_t n = recvfrom(sock, rx, sizeof(rx), 0, (struct sockaddr *)&from, &fl);
        if (n < 0) { if (errno == EINTR) { attempt--; continue; } perror("recvfrom"); return -1; }
        uint8_t type; uint64_t rxid;
        /* Ignore packets not coming from the endpoint to which we sent. */
        if (!same_ipv4_endpoint(&from, dst)) continue;
        if (parse_common(rx, (size_t)n, &type, &rxid) < 0 || rxid != xid) continue;
        if (type == PKT_FILE_HDR_ACK && n >= 24) {
            uint16_t status = get_u16(rx + 16);
            if (status != 0) { fprintf(stderr, "Receiver rejected FILE_HDR (status=%u)\n", status); return -1; }
            if (get_u16(rx + 18) != rsize || get_u32(rx + 20) != blast_m) {
                fprintf(stderr, "Receiver parameter mismatch\n"); return -1;
            }
            return 0;
        }
        if (type == PKT_ERROR) { fprintf(stderr, "Receiver returned ERROR during setup\n"); return -1; }
    }
    fprintf(stderr, "FILE_HDR timed out after %d retries\n", MAX_RETRIES);
    return -1;
}

/*
 * Send a contiguous record interval. Each DATA packet contains one segment
 * descriptor (first,last) followed by the corresponding record bytes.
 *
 * The protocol permits up to 16 records per DATA packet. We additionally
 * cap each datagram at DEFAULT_DGRAM_LIMIT to avoid IP fragmentation on
 * ordinary Ethernet/Wi-Fi paths. Consequently 1024-byte records are normally
 * sent one per datagram, while smaller records can be packed more densely.
 *
 * This function is also the selective-repair primitive: when REC_MISS asks
 * for [a,b], the sender uses pread() to read exactly that interval again.
 */
static int send_record_range(int sock, const struct sockaddr_in *dst, int fd,
                             uint64_t xid, uint64_t fsize, uint16_t rsize,
                             uint32_t blast_start, uint32_t blast_end,
                             uint32_t first, uint32_t last, int repair,
                             struct stats *st) {
    if (first < blast_start || last > blast_end || first > last) return -1;
    const size_t data_header = DATA_MIN_LEN;
    uint32_t max_by_size = (DEFAULT_DGRAM_LIMIT - data_header) / rsize;
    if (max_by_size == 0) max_by_size = 1;
    if (max_by_size > MAX_RECORDS_PER_PACKET) max_by_size = MAX_RECORDS_PER_PACKET;

    /* Producer reads ahead into a bounded queue while this thread sends UDP packets. */
    struct read_queue q; memset(&q, 0, sizeof(q));
    q.fd = fd; q.file_size = fsize; q.record_size = rsize; q.first = first; q.last = last;
    pthread_mutex_init(&q.mu, NULL); pthread_cond_init(&q.not_empty, NULL);
    pthread_cond_init(&q.not_full, NULL);
    pthread_t reader;
    int thread_rc = pthread_create(&reader, NULL, reader_main, &q);
    if (thread_rc != 0) {
        fprintf(stderr, "pthread_create(reader): %s\n", strerror(thread_rc));
        read_queue_destroy(&q);
        return -1;
    }

    uint32_t cur = first;
    int result = 0;
    while (cur <= last) {
        uint32_t count = last - cur + 1;
        if (count > max_by_size) count = max_by_size;
        uint32_t seg_end = cur + count - 1;
        uint8_t pkt[DEFAULT_DGRAM_LIMIT];
        make_common(pkt, PKT_DATA, xid);
        put_u32(pkt + 16, blast_start); put_u32(pkt + 20, blast_end);
        put_u16(pkt + 24, 1); put_u16(pkt + 26, 0);
        put_u32(pkt + 32, cur); put_u32(pkt + 36, seg_end);
        size_t pos = data_header;
        uint64_t payload_len = 0;
        for (uint32_t i = 0; i < count; i++) {
            struct read_task task;
            int pop_rc = read_queue_pop(&q, &task);
            if (pop_rc != 0 || task.recno != cur + i) {
                fprintf(stderr, "Asynchronous file reader failed or returned out-of-order record\n");
                result = -1; goto cleanup;
            }
            memcpy(pkt + pos, task.data, task.len);
            pos += task.len; payload_len += task.len;
        }
        put_u32(pkt + 28, (uint32_t)payload_len);
        if (send_packet(sock, dst, pkt, pos) < 0) { perror("sendto DATA"); result = -1; goto cleanup; }
        st->wire_bytes += pos;
        if (repair) { st->repair_packets++; st->repair_payload_bytes += payload_len; }
        else { st->initial_packets++; st->initial_payload_bytes += payload_len; }
        cur = seg_end + 1;
    }

cleanup:
    pthread_mutex_lock(&q.mu); q.stop = 1; pthread_cond_broadcast(&q.not_full);
    pthread_mutex_unlock(&q.mu);
    pthread_join(reader, NULL);
    read_queue_destroy(&q);
    return result;
}

/* Ask the receiver to report every missing record in this blast interval. */
static int send_blast_over(int sock, const struct sockaddr_in *dst,
                           uint64_t xid, uint32_t first, uint32_t last,
                           struct stats *st) {
    uint8_t pkt[24]; make_common(pkt, PKT_IS_BLAST_OVER, xid);
    put_u32(pkt + 16, first); put_u32(pkt + 20, last);
    return send_counted(sock, dst, pkt, sizeof(pkt), st, 1);
}

/*
 * Wait for REC_MISS. If the query or response is lost, resend the same
 * IS_BLAST_OVER. Duplicate queries are safe because the receiver recomputes
 * the answer from its monotonically increasing receive bitmap.
 *
 * out stores pairs [start0,end0,start1,end1,...]. The caller allocates room
 * for at least 2 * blast_length uint32_t values.
 */
static int get_missing_ranges(int sock, const struct sockaddr_in *dst,
                              uint64_t xid, uint32_t first, uint32_t last,
                              uint32_t *out, uint16_t *out_n,
                              struct stats *st) {
    for (int attempt = 0; attempt <= MAX_RETRIES; attempt++) {
        if (send_blast_over(sock, dst, xid, first, last, st) < 0) return -1;
        if (attempt) st->control_retries++;
        int pr = wait_readable(sock, ACK_TIMEOUT_MS);
        if (pr < 0) { perror("poll"); return -1; }
        if (pr == 0) continue;
        uint8_t rx[MAX_UDP_PAYLOAD]; struct sockaddr_in from; socklen_t fl = sizeof(from);
        ssize_t n = recvfrom(sock, rx, sizeof(rx), 0, (struct sockaddr *)&from, &fl);
        if (n < 0) { if (errno == EINTR) { attempt--; continue; } perror("recvfrom"); return -1; }
        uint8_t type; uint64_t rxid;
        if (!same_ipv4_endpoint(&from, dst)) continue;
        if (parse_common(rx, (size_t)n, &type, &rxid) < 0 || rxid != xid) continue;
        if (type != PKT_REC_MISS || (size_t)n < REC_MISS_FIXED_LEN) continue;
        uint32_t rfirst = get_u32(rx + 16), rlast = get_u32(rx + 20);
        uint16_t nr = get_u16(rx + 24);
        if (rfirst != first || rlast != last || get_u16(rx + 26) != 0 ||
            (size_t)n != REC_MISS_FIXED_LEN + 8u * nr) continue;
        if (nr > (MAX_UDP_PAYLOAD - REC_MISS_FIXED_LEN) / 8u ||
            nr > (uint16_t)(last - first + 1u)) continue;
        uint32_t previous_end = first - 1u;
        for (uint16_t i = 0; i < nr; i++) {
            out[2u * i] = get_u32(rx + REC_MISS_FIXED_LEN + 8u * i);
            out[2u * i + 1] = get_u32(rx + REC_MISS_FIXED_LEN + 8u * i + 4u);
            if (out[2u * i] < first || out[2u * i + 1] > last ||
                out[2u * i] <= previous_end ||
                out[2u * i] > out[2u * i + 1]) {
                fprintf(stderr, "Malformed or overlapping REC_MISS intervals\n");
                return -1;
            }
            previous_end = out[2u * i + 1];
        }
        *out_n = nr;
        return 0;
    }
    fprintf(stderr, "IS_BLAST_OVER timed out after %d retries\n", MAX_RETRIES);
    return -1;
}

/*
 * PHASE 3 (sender): disconnect only after the final blast returned an empty
 * REC_MISS. The ACK is an implementation-level completion handshake; the
 * receiver stays alive for LINGER_SECONDS to answer delayed duplicates.
 */
static int disconnect_receiver(int sock, const struct sockaddr_in *dst,
                               uint64_t xid, struct stats *st) {
    uint8_t pkt[COMMON_LEN]; make_common(pkt, PKT_DISCONNECT, xid);
    for (int attempt = 0; attempt <= MAX_RETRIES; attempt++) {
        if (send_counted(sock, dst, pkt, sizeof(pkt), st, 1) < 0) return -1;
        if (attempt) st->control_retries++;
        int pr = wait_readable(sock, ACK_TIMEOUT_MS);
        if (pr < 0) { perror("poll"); return -1; }
        if (pr == 0) continue;
        uint8_t rx[256]; struct sockaddr_in from; socklen_t fl = sizeof(from);
        ssize_t n = recvfrom(sock, rx, sizeof(rx), 0, (struct sockaddr *)&from, &fl);
        if (n < 0) { if (errno == EINTR) { attempt--; continue; } perror("recvfrom"); return -1; }
        uint8_t type; uint64_t rxid;
        if (!same_ipv4_endpoint(&from, dst)) continue;
        if (parse_common(rx, (size_t)n, &type, &rxid) == 0 && rxid == xid) {
            if (type == PKT_DISCONNECT_ACK && (size_t)n == DISCONNECT_LEN)
                return 0;
            if (type == PKT_ERROR) {
                fprintf(stderr, "Receiver rejected DISCONNECT / completion state\n");
                return -1;
            }
        }
    }
    fprintf(stderr, "Warning: file data was acknowledged, but DISCONNECT_ACK was not received\n");
    return 1;
}

/* Parse a decimal command-line value without accepting signs or trailing text. */
static int parse_uint_arg(const char *s, uint64_t min_value,
                          uint64_t max_value, uint64_t *out) {
    char *end = NULL;
    if (!s || !*s) return -1;
    for (const char *p = s; *p; p++)
        if (*p < '0' || *p > '9') return -1;
    errno = 0;
    unsigned long long value = strtoull(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' ||
        value < min_value || value > max_value) return -1;
    *out = (uint64_t)value;
    return 0;
}

static const char *base_name(const char *p) {
    const char *s = strrchr(p, '/'); return s ? s + 1 : p;
}

/* Entry point: command line -> setup -> all blasts -> disconnect -> stats. */
int main(int argc, char **argv) {
    if (argc < 5 || argc > 7) {
        fprintf(stderr, "Usage: %s <proxy-host> <proxy-port> <input-file> <remote-name> [record-size=1024] [M=1000]\n", argv[0]);
        return 2;
    }
    const char *host = argv[1], *port = argv[2], *path = argv[3];
    const char *remote_name = argv[4][0] ? argv[4] : base_name(path);
    uint64_t parsed_rsize = 1024, parsed_m = 1000;
    /* for testing pruposes, in the scenario that the file is added in correctly for the ports are added incorrectly in the command, this is for parsing errors*/
    fprintf(stderr, "DEBUG: argc = %d\n", argc);
    fprintf(stderr, "DEBUG: argv[5] = <%s>\n", argc > 5 ? argv[5] : "MISSING");
    fprintf(stderr, "DEBUG: argv[6] = <%s>\n", argc > 6 ? argv[6] : "MISSING");
    if ((argc >= 6 && parse_uint_arg(argv[5], MIN_RECORD_SIZE, MAX_RECORD_SIZE,
                                     &parsed_rsize) < 0) ||
        (argc >= 7 && parse_uint_arg(argv[6], MIN_BLAST_M, MAX_BLAST_M,
                                     &parsed_m) < 0) ||
        !(parsed_rsize == 256 || parsed_rsize == 512 || parsed_rsize == 1024)) {
        fprintf(stderr, "record-size must be 256, 512, or 1024; M must be 200..10000\n");
        return 2;
    }
    uint16_t rsize = (uint16_t)parsed_rsize;
    uint32_t blast_m = (uint32_t)parsed_m;

    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror("open input file"); return 1; }
    struct stat sb;
    if (fstat(fd, &sb) < 0 || sb.st_size < 0) { perror("fstat"); close(fd); return 1; }
    uint64_t fsize = (uint64_t)sb.st_size;
    uint32_t total = total_records(fsize, rsize);
    if (fsize && total == 0) { fprintf(stderr, "File too large for 32-bit record numbering\n"); close(fd); return 1; }
    if (strlen(remote_name) == 0 || strlen(remote_name) > MAX_FILENAME ||
        strchr(remote_name, '/') || strcmp(remote_name, ".") == 0 || strcmp(remote_name, "..") == 0) {
        fprintf(stderr, "remote-name must be a simple filename, not a path\n"); close(fd); return 2;
    }

    struct sockaddr_in proxy;
    if (resolve_ipv4(host, port, &proxy, 0) < 0) { close(fd); return 1; }
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) { perror("socket"); close(fd); return 1; }
    struct stats st = {0};
    uint64_t xid = make_xid();
    struct timespec t0, t_setup_done, t_data_done, t_end;
    (void)clock_gettime(CLOCK_MONOTONIC, &t0);

    fprintf(stderr, "BLAST sender: file=%s bytes=%" PRIu64 " records=%u record_size=%u M=%u xid=%" PRIu64 "\n",
            path, fsize, total, rsize, blast_m, xid);

    if (send_file_header(sock, &proxy, xid, fsize, rsize, blast_m, remote_name, &st) < 0) {
        close(sock); close(fd); return 1;
    }

    (void)clock_gettime(CLOCK_MONOTONIC, &t_setup_done);

    uint32_t blast_start = 1;
    while (blast_start <= total) {
        uint32_t blast_end = total - blast_start + 1 > blast_m ? blast_start + blast_m - 1 : total;
        fprintf(stderr, "Sending blast [%u,%u]\n", blast_start, blast_end);
        if (send_record_range(sock, &proxy, fd, xid, fsize, rsize,
                              blast_start, blast_end, blast_start, blast_end, 0, &st) < 0) {
            close(sock); close(fd); return 1;
        }

        for (;;) {
            uint32_t *ranges = calloc((size_t)(blast_end - blast_start + 1) * 2u, sizeof(uint32_t));
            if (!ranges) { perror("calloc"); close(sock); close(fd); return 1; }
            uint16_t nr = 0;
            int rc = get_missing_ranges(sock, &proxy, xid, blast_start, blast_end, ranges, &nr, &st);
            if (rc < 0) { free(ranges); close(sock); close(fd); return 1; }
            if (nr == 0) {
                free(ranges);
                fprintf(stderr, "Blast [%u,%u] complete\n", blast_start, blast_end);
                break;
            }
            fprintf(stderr, "Blast [%u,%u]: retransmitting %u missing interval(s)\n", blast_start, blast_end, nr);
            for (uint16_t i = 0; i < nr; i++) {
                uint32_t a = ranges[2u * i], b = ranges[2u * i + 1];
                if (send_record_range(sock, &proxy, fd, xid, fsize, rsize,
                                      blast_start, blast_end, a, b, 1, &st) < 0) {
                    free(ranges); close(sock); close(fd); return 1;
                }
            }
            free(ranges);
        }
        blast_start = blast_end + 1;
    }

    (void)clock_gettime(CLOCK_MONOTONIC, &t_data_done);
    int fin_rc = disconnect_receiver(sock, &proxy, xid, &st);
    (void)clock_gettime(CLOCK_MONOTONIC, &t_end);

    /* Report both data-phase goodput and end-to-end goodput. */
    double setup_s = elapsed_seconds(t0, t_setup_done);
    double data_s = elapsed_seconds(t_setup_done, t_data_done);
    double end_to_end_s = elapsed_seconds(t0, t_end);
    if (data_s <= 0.0) data_s = 1e-9;
    if (end_to_end_s <= 0.0) end_to_end_s = 1e-9;
    double data_goodput_mbps = ((double)fsize * 8.0) / data_s / 1e6;
    double e2e_goodput_mbps = ((double)fsize * 8.0) / end_to_end_s / 1e6;
    printf("RESULT file_bytes=%" PRIu64 " record_size=%u blast_M=%u transfer_id=%" PRIu64
           " setup_s=%.6f data_phase_s=%.6f end_to_end_s=%.6f "
           "data_goodput_mbps=%.6f end_to_end_goodput_mbps=%.6f "
           "initial_data_packets=%" PRIu64 " repair_data_packets=%" PRIu64 " "
           "control_packets=%" PRIu64 " control_retries=%" PRIu64 " "
           "initial_payload_bytes=%" PRIu64 " repair_payload_bytes=%" PRIu64 " wire_bytes=%" PRIu64 "\n",
           fsize, rsize, blast_m, xid, setup_s, data_s, end_to_end_s,
           data_goodput_mbps, e2e_goodput_mbps, st.initial_packets, st.repair_packets,
           st.control_packets, st.control_retries, st.initial_payload_bytes,
           st.repair_payload_bytes, st.wire_bytes);

    close(sock); close(fd);
    return fin_rc == 0 ? 0 : 1;
}
