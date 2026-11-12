/*
 * UDP garbler / loss-injection proxy.
 *
 * The sender sends to this process, not directly to the receiver. The garbler
 * forwards sender-to-receiver datagrams to the configured receiver address;
 * replies from that receiver are forwarded to the sender's remembered UDP
 * endpoint. Each datagram in either direction is independently dropped with
 * the configured Bernoulli probability. This makes control-packet loss
 * measurable as well as DATA-packet loss.
 *
 * For a two-machine experiment, run this program on the sender's machine.
 */
#include "blast_protocol.h"
#include <signal.h>

static volatile sig_atomic_t stop_flag = 0;
static void on_signal(int sig) { (void)sig; stop_flag = 1; }

/* Separate directional and packet-type counters make observed loss auditable. */
struct counters {
    uint64_t seen[2], dropped[2], forwarded[2], bytes[2];
    uint64_t by_type[2][9];
    uint64_t dropped_by_type[2][9], forwarded_by_type[2][9];
};

/* Entry point: bind the proxy port and relay datagrams until Ctrl-C. */
int main(int argc, char **argv) {
    if (argc < 5 || argc > 6) {
        fprintf(stderr, "Usage: %s <listen-port> <receiver-ip> <receiver-port> <loss-percent> [seed]\n", argv[0]);
        return 2;
    }
    char *endp = NULL;
    double loss = strtod(argv[4], &endp);
    if (!endp || *endp || loss < 0.0 || loss > 100.0) {
        fprintf(stderr, "loss-percent must be between 0 and 100\n"); return 2;
    }
    unsigned int seed = argc == 6 ? (unsigned int)strtoul(argv[5], NULL, 10) : (unsigned int)time(NULL);
    struct sockaddr_in bind_addr, receiver;
    if (resolve_ipv4("0.0.0.0", argv[1], &bind_addr, 1) < 0 ||
        resolve_ipv4(argv[2], argv[3], &receiver, 0) < 0) return 1;
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) { perror("socket"); return 1; }
    int rcvbuf = 4 * 1024 * 1024;
    (void)setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) { perror("bind"); close(sock); return 1; }

    struct sigaction sa; memset(&sa, 0, sizeof(sa)); sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask); sigaction(SIGINT, &sa, NULL); sigaction(SIGTERM, &sa, NULL);

    struct sockaddr_in sender; memset(&sender, 0, sizeof(sender)); int have_sender = 0;
    struct counters c; memset(&c, 0, sizeof(c));
    fprintf(stderr, "Garbler listening UDP :%s -> receiver %s:%s, loss=%.2f%% seed=%u\n",
            argv[1], argv[2], argv[3], loss, seed);

    while (!stop_flag) {
        int pr = wait_readable(sock, 1000);
        if (pr < 0) { perror("poll"); break; }
        if (pr == 0) continue;
        uint8_t buf[MAX_UDP_PAYLOAD]; struct sockaddr_in src; socklen_t sl = sizeof(src);
        ssize_t n = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr *)&src, &sl);
        if (n < 0) { if (errno == EINTR) continue; perror("recvfrom"); break; }

        int dir;
        struct sockaddr_in *dst;
        uint8_t type = 0;
        uint64_t xid = 0;
        int valid_packet = parse_common(buf, (size_t)n, &type, &xid) == 0;
        (void)xid;

        if (same_ipv4_endpoint(&src, &receiver)) {
            dir = 1; /* receiver -> sender */
            if (!have_sender) continue;
            dst = &sender;
        } else {
            dir = 0; /* sender -> receiver */
            if (!have_sender) {
                /* The first packet identifies the sender and must be FILE_HDR. */
                if (!valid_packet || type != PKT_FILE_HDR) continue;
                sender = src;
                have_sender = 1;
            } else if (!same_ipv4_endpoint(&src, &sender)) {
                /* Do not let an unrelated UDP client hijack this one-transfer proxy. */
                continue;
            }
            dst = &receiver;
        }
        c.seen[dir]++; c.bytes[dir] += (uint64_t)n;
        if (valid_packet && type < 9)
            c.by_type[dir][type]++;

        double r = (double)rand_r(&seed) / ((double)RAND_MAX + 1.0);
        if (r < loss / 100.0) {
            c.dropped[dir]++;
            if (type < 9) c.dropped_by_type[dir][type]++;
            continue;
        }
        if (sendto(sock, buf, (size_t)n, 0, (struct sockaddr *)dst, sizeof(*dst)) != n) {
            if (errno != EINTR) perror("garbler sendto");
            continue;
        }
        c.forwarded[dir]++;
        if (type < 9) c.forwarded_by_type[dir][type]++;
    }

    printf("GARBLER_STATS loss_configured_pct=%.3f\n", loss);
    const char *names[2] = {"sender_to_receiver", "receiver_to_sender"};
    for (int d = 0; d < 2; d++) {
        double observed = c.seen[d] ? 100.0 * (double)c.dropped[d] / (double)c.seen[d] : 0.0;
        printf("direction=%s seen=%" PRIu64 " dropped=%" PRIu64 " forwarded=%" PRIu64
               " observed_loss_pct=%.4f bytes_seen=%" PRIu64 "\n",
               names[d], c.seen[d], c.dropped[d], c.forwarded[d], observed, c.bytes[d]);
    }
    const char *types[9] = {"unused", "FILE_HDR", "FILE_HDR_ACK", "DATA", "IS_BLAST_OVER", "REC_MISS", "DISCONNECT", "DISCONNECT_ACK", "ERROR"};
    for (int d = 0; d < 2; d++) {
        for (int t = 1; t < 9; t++)
            if (c.by_type[d][t])
                printf("type direction=%s packet=%s seen=%" PRIu64 " dropped=%" PRIu64 " forwarded=%" PRIu64 "\n",
                   names[d], types[t], c.by_type[d][t], c.dropped_by_type[d][t], c.forwarded_by_type[d][t]);
    }
    close(sock);
    return 0;
}
