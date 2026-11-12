#ifndef BLAST_PROTOCOL_H
#define BLAST_PROTOCOL_H

/*
 * BLAST protocol definitions and small, shared POSIX/Linux helpers.
 *
 * IMPORTANT DESIGN RULE:
 *   We never send a C structure directly over UDP. C compilers may insert
 *   padding, and machines may use different byte orders. Instead, every
 *   integer field is encoded/decoded at a fixed byte offset in network byte
 *   order (big-endian). The offsets below are therefore the wire protocol.
 *
 * The course handout describes records using 1-based inclusive record
 * numbers. This implementation preserves that convention on the wire.
 * File offsets are computed separately as (record_number - 1) * record_size.
 */

#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <netdb.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* ---------- Protocol-wide limits ---------- */

#define BLAST_MAGIC             0x424c5354u /* ASCII "BLST" */
#define BLAST_VERSION           1u

#define COMMON_LEN              16u
#define MAX_UDP_PAYLOAD         65507u /* Maximum UDP payload for IPv4. */
#define DEFAULT_DGRAM_LIMIT     1400u  /* Conservative MTU-friendly budget. */

#define MIN_RECORD_SIZE         256u
#define MAX_RECORD_SIZE         1024u
#define MAX_RECORDS_PER_PACKET  16u
#define MIN_BLAST_M             200u
#define MAX_BLAST_M             10000u
#define MAX_FILENAME            200u

#define MAX_RETRIES             10
#define ACK_TIMEOUT_MS          500
#define LINGER_SECONDS          5

/* Fixed wire lengths, including the 16-byte common header. */
#define FILE_HDR_FIXED_LEN      32u
#define FILE_HDR_ACK_LEN        24u
#define IS_BLAST_OVER_LEN       24u
#define DATA_FIXED_LEN          32u /* Common header + DATA metadata, no segment. */
#define DATA_SEGMENT_LEN        8u
#define DATA_MIN_LEN            (DATA_FIXED_LEN + DATA_SEGMENT_LEN)
#define REC_MISS_FIXED_LEN      28u
#define DISCONNECT_LEN          COMMON_LEN

/* ---------- Packet type values on the wire ---------- */

enum packet_type {
    PKT_FILE_HDR       = 1,
    PKT_FILE_HDR_ACK   = 2,
    PKT_DATA           = 3,
    PKT_IS_BLAST_OVER  = 4,
    PKT_REC_MISS       = 5,
    PKT_DISCONNECT     = 6,
    PKT_DISCONNECT_ACK = 7,
    PKT_ERROR          = 8
};

/*
 * Common 16-byte header:
 *   bytes  0..3 : magic       (u32)
 *   byte      4 : version     (u8)
 *   byte      5 : packet type (u8)
 *   bytes  6..7 : reserved    (u16, must be zero)
 *   bytes 8..15 : transfer ID (u64)
 */

/* ---------- Network-byte-order serialization ---------- */

static inline void put_u16(uint8_t *p, uint16_t v) {
    v = htons(v);
    memcpy(p, &v, sizeof(v));
}

static inline void put_u32(uint8_t *p, uint32_t v) {
    v = htonl(v);
    memcpy(p, &v, sizeof(v));
}

/* Portable 64-bit host/network conversion using the 32-bit POSIX primitive. */
static inline uint64_t host_to_be64(uint64_t x) {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return ((uint64_t)htonl((uint32_t)(x & 0xffffffffULL)) << 32) |
           (uint64_t)htonl((uint32_t)(x >> 32));
#else
    return x;
#endif
}

static inline uint64_t be64_to_host(uint64_t x) {
    return host_to_be64(x);
}

static inline void put_u64(uint8_t *p, uint64_t v) {
    uint64_t n = host_to_be64(v);
    memcpy(p, &n, sizeof(n));
}

static inline uint16_t get_u16(const uint8_t *p) {
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return ntohs(v);
}

static inline uint32_t get_u32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return ntohl(v);
}

static inline uint64_t get_u64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return be64_to_host(v);
}

/* Build and validate the common header. */
static inline void make_common(uint8_t *p, uint8_t type, uint64_t xid) {
    put_u32(p, BLAST_MAGIC);
    p[4] = BLAST_VERSION;
    p[5] = type;
    put_u16(p + 6, 0);
    put_u64(p + 8, xid);
}

static inline int parse_common(const uint8_t *p, size_t n,
                               uint8_t *type, uint64_t *xid) {
    if (n < COMMON_LEN || get_u32(p) != BLAST_MAGIC ||
        p[4] != BLAST_VERSION || get_u16(p + 6) != 0 ||
        p[5] < PKT_FILE_HDR || p[5] > PKT_ERROR) {
        return -1;
    }
    *type = p[5];
    *xid = get_u64(p + 8);
    return 0;
}

/* ---------- Record/file arithmetic ---------- */

/*
 * Return the number of 1-based records needed to represent file_size bytes.
 * UINT32_MAX is reserved as an invalid/sentinel value so that advancing a
 * 32-bit record cursor by one cannot wrap around.
 */
static inline uint32_t total_records(uint64_t file_size, uint16_t rec_size) {
    if (rec_size == 0) return 0;
    uint64_t n = file_size / rec_size + (file_size % rec_size != 0);
    return n >= UINT32_MAX ? 0 : (uint32_t)n;
}

/* The final record may be shorter than the selected record size. */
static inline uint16_t record_length(uint64_t file_size, uint16_t rec_size,
                                     uint32_t recno) {
    if (rec_size == 0 || recno == 0) return 0;
    uint64_t offset = (uint64_t)(recno - 1u) * rec_size;
    if (offset >= file_size) return 0;
    uint64_t remaining = file_size - offset;
    return (uint16_t)(remaining < rec_size ? remaining : rec_size);
}

/* Read exactly len bytes at an explicit offset, retrying interrupted calls. */
static inline int pread_full(int fd, void *buf, size_t len, off_t off) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, (uint8_t *)buf + done,
                          len - done, off + (off_t)done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

/* Write exactly len bytes at an explicit offset, retrying interrupted calls. */
static inline int pwrite_full(int fd, const void *buf, size_t len, off_t off) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = pwrite(fd, (const uint8_t *)buf + done,
                           len - done, off + (off_t)done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

/* ---------- Timing, endpoint, socket and address helpers ---------- */

static inline double elapsed_seconds(struct timespec a, struct timespec b) {
    return (double)(b.tv_sec - a.tv_sec) +
           (double)(b.tv_nsec - a.tv_nsec) / 1e9;
}

/* Unique enough for this single-transfer teaching prototype; not a secret. */
static inline uint64_t make_xid(void) {
    struct timespec ts;
    (void)clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t id = ((uint64_t)ts.tv_sec << 32) ^ (uint64_t)ts.tv_nsec ^
                  ((uint64_t)getpid() << 16);
    return id ? id : 1u;
}

static inline int same_ipv4_endpoint(const struct sockaddr_in *a,
                                     const struct sockaddr_in *b) {
    return a->sin_family == b->sin_family &&
           a->sin_port == b->sin_port &&
           a->sin_addr.s_addr == b->sin_addr.s_addr;
}

/* Resolve IPv4 UDP addresses. Set passive=1 for a local bind address. */
static inline int resolve_ipv4(const char *host, const char *port,
                               struct sockaddr_in *out, int passive) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (passive) hints.ai_flags = AI_PASSIVE;

    int rc = getaddrinfo(host, port, &hints, &res);
    if (rc != 0 || !res) {
        fprintf(stderr, "getaddrinfo(%s): %s\n",
                host ? host : "(any)", gai_strerror(rc));
        if (res) freeaddrinfo(res);
        return -1;
    }
    memcpy(out, res->ai_addr, sizeof(*out));
    freeaddrinfo(res);
    return 0;
}

/* Wait until a UDP socket is readable, or return 0 when the timeout expires. */
static inline int wait_readable(int fd, int timeout_ms) {
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;

    int rc;
    do {
        rc = poll(&pfd, 1, timeout_ms);
    } while (rc < 0 && errno == EINTR);
    return rc;
}

/* UDP sends are atomic: success means the complete datagram was accepted. */
static inline int send_packet(int fd, const struct sockaddr_in *dst,
                              const uint8_t *buf, size_t len) {
    ssize_t n = sendto(fd, buf, len, 0,
                       (const struct sockaddr *)dst, sizeof(*dst));
    return n == (ssize_t)len ? 0 : -1;
}

#endif /* BLAST_PROTOCOL_H */
