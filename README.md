# BLAST: reliable file transfer over UDP (Linux C)
`THIS IS TO BE DELETED LATER: under development is still the readme I plan to add more stuff to it for detail, additionally I plan to change the FSM_DESIGN file significantly and write down things that are important for the report`

This project is a teaching implementation of the three-phase BLAST protocol in the CSc412 file-transfer handout. It is intended to run between **two separate Linux machines** and to support controlled packet-loss experiments through a separate UDP garbler.

The implementation is deliberately explicit: the packet format, record numbering, sender/receiver state transitions, timeout behavior, and missing-record bitmap are all visible in the source. It borrows engineering ideas associated with high-throughput UDP transfer systems—explicit-offset file I/O, bitmap gap tracking, bounded queues, and selective retransmission—but it implements the course handout's record/blast protocol rather than a different byte-offset protocol.

---

## 1. Files in this project

```text
blast_udp_project/
├── sender.c              # Sender: FILE_HDR, blasts, selective repair, DISCONNECT
├── receiver.c            # Receiver: FILE_HDR_ACK, bitmap, async disk writer, REC_MISS, linger
├── blast_protocol.h      # Wire format, packet IDs, serialization, shared helpers
├── garbler.c             # UDP proxy that independently drops packets in both directions
├── FSM_DESIGN.md         # Sender and receiver FSMs, events, actions, invariants
├── Makefile              # Build and test targets
└── tests/
    └── test_local.sh     # Local end-to-end smoke test with packet loss
```

### Build dependencies

- Linux (Raspberry Pi OS, Ubuntu, Debian, or Ubuntu under WSL are all suitable)
- GCC or another C11 compiler
- GNU Make
- POSIX threads (`pthread`, included with the normal Linux C toolchain)
- Python 3 only for the optional smoke-test script

On Debian/Ubuntu/Raspberry Pi OS:

```bash
sudo apt update
sudo apt install build-essential python3
```

On Ubuntu in WSL, run those commands inside the WSL terminal.

---

## 2. Build

From the project directory:

```bash
make clean
make
```

This creates:

- `sender`
- `receiver`
- `garbler`

The Makefile enables warnings and compiles with 64-bit file offsets. No external libraries are required beyond the standard C library and pthreads.

To run the included local test:

```bash
make test
```

The test creates a temporary file, starts a receiver and a garbler on localhost, sends the file through a configured loss rate, and compares the received file with the original using `cmp`.

---

## 3. Protocol theory and design

### 3.1 Why UDP needs BLAST-level reliability

UDP provides datagrams, not a reliable byte stream. A UDP datagram may be lost, duplicated, or arrive out of order. UDP does not automatically retransmit lost application data.

BLAST uses UDP to avoid per-packet acknowledgments. Instead, it sends a group of records (a **blast**) and asks the receiver which records are missing. Only those missing records are retransmitted.

This implementation handles loss of:

- `FILE_HDR` by retransmitting the same header after a timeout;
- `FILE_HDR_ACK` by allowing the duplicate header to produce another ACK;
- DATA packets by identifying missing records in `REC_MISS`;
- `IS_BLAST_OVER` by retransmitting the same query;
- `REC_MISS` by retransmitting the same query and having the receiver recompute its current answer;
- `DISCONNECT_ACK` by retransmitting `DISCONNECT`, which the receiver answers during its linger period.

### 3.2 Records and byte offsets

The sender chooses a fixed record size from:

```text
256, 512, or 1024 bytes
```

The selected size does not change during a transfer. The file is divided into 1-based records. The last record may be shorter than the chosen record size if the file size is not an exact multiple.

For record number `r` and record size `R`:

```text
byte_offset(r) = (r - 1) * R
```

The byte offset is used with `pread()` and `pwrite()`. The **record number** is used in DATA segment descriptors and in `REC_MISS` intervals. Keeping these two notions separate is important: the protocol asks for missing *records*, not missing arbitrary byte ranges.

### 3.3 Blasts

The sender divides the file's records into consecutive blasts of at most `M` records. The handout specifies:

```text
200 <= M <= 10000
```

For example, with `M=1000`, a file containing 2,637 records is sent as:

```text
blast 1: records 1..1000
blast 2: records 1001..2000
blast 3: records 2001..2637
```

The sender does not advance to the next blast until it receives a `REC_MISS` with an empty list for the current blast.

### 3.4 DATA packets and segments

The handout permits a DATA packet to contain up to 16 records, grouped into one or more segments. A segment is an inclusive pair:

```text
(start_record, end_record)
```

The DATA packet carries a segment count and a list of those pairs, followed by the bytes of the records in descriptor order. This sender currently emits **one contiguous segment per DATA packet**. The receiver accepts multiple disjoint, ascending segments and validates them.

There are two separate limits:

1. The handout's maximum of 16 records per DATA packet.
2. This implementation's conservative 1,400-byte UDP datagram budget.

The 1,400-byte budget avoids depending on IP fragmentation on typical Ethernet/Wi-Fi networks. It means a DATA packet may contain fewer than 16 records: typically five 256-byte records, two 512-byte records, or one 1024-byte record, after allowing for protocol headers.

### 3.5 Missing-record bitmap

The receiver allocates one bit per file record:

- bit `0`: that record has not yet been successfully written;
- bit `1`: that record has been successfully written.

When a DATA packet arrives, the receiver validates it and places its records in a bounded writer queue. A separate writer thread performs `pwrite()` at the correct byte offset. **Only after `pwrite()` succeeds does the writer thread set the corresponding bitmap bit.**

When the receiver receives `IS_BLAST_OVER(a,b)`, it first waits for all earlier queued writes to finish. It then scans bits for records `a` through `b`, compresses each consecutive run of zero bits into an inclusive interval, and returns those intervals in `REC_MISS`.

For example, if records 1 through 38 were queried and the receiver has records 1–4, 7, 11–20, and 30–31, then the missing intervals are:

```text
(5,6), (8,10), (21,29), (32,38)
```

A `REC_MISS` with zero intervals means that every record in the queried blast is present.

The bitmap is authoritative. The receiver calls `ftruncate()` when creating the output file, so the file can have its final apparent length even when some portions have not arrived. File size alone therefore cannot be used to decide that a transfer is complete.

### 3.6 Asynchronous buffers

The handout emphasizes that disk reads, network transmission, and disk writes may proceed asynchronously. The implementation models that with bounded queues and pthreads:

- **Sender:** a producer thread uses `pread()` to read records into a 64-record queue while the main thread builds and sends DATA packets.
- **Receiver:** the UDP thread validates incoming DATA and copies records into a 256-record queue while the writer thread performs `pwrite()` calls.

The queues are bounded so the program does not allocate memory proportional to the entire file. If the receiver's queue fills, the network thread waits for the writer to free space; this is simple backpressure for the prototype.

### 3.7 Phase 3 and receiver linger

After the final blast receives an empty `REC_MISS`, the sender sends `DISCONNECT`. This implementation adds a `DISCONNECT_ACK` response so the sender can tell whether the receiver received the disconnect message.

After acknowledging, the receiver remains alive for five seconds. During that interval it can:

- repeat `DISCONNECT_ACK` if `DISCONNECT` is retransmitted;
- repeat the appropriate `REC_MISS` if a delayed duplicate `IS_BLAST_OVER` arrives.

This is the linger behavior described in the handout. It prevents the receiver from disappearing immediately after one potentially lossy final exchange.

---

## 4. Wire protocol

All multi-byte integers are encoded in **network byte order** (big-endian). The code serializes fields into byte arrays explicitly; it does not transmit native C structures.

### 4.1 Common header (16 bytes)

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | Magic number `BLST` (`0x424c5354`) |
| 4 | 1 | Protocol version (`1`) |
| 5 | 1 | Packet type |
| 6 | 2 | Reserved, must be zero |
| 8 | 8 | Transfer ID |

### 4.2 Packet bodies

| Packet | Body fields after common header |
|---|---|
| `FILE_HDR` | file size (u64), record size (u16), blast `M` (u32), filename length (u16), filename bytes |
| `FILE_HDR_ACK` | status (u16), accepted record size (u16), accepted `M` (u32) |
| `DATA` | blast start (u32), blast end (u32), segment count (u16), reserved (u16), payload length (u32), segment descriptors (two u32 values each), record bytes |
| `IS_BLAST_OVER` | first record (u32), last record (u32) |
| `REC_MISS` | queried first (u32), queried last (u32), interval count (u16), reserved (u16), then `(first,last)` u32 pairs |
| `DISCONNECT` | no body |
| `DISCONNECT_ACK` | no body |
| `ERROR` | error code (u16) |

The `DATA` segment descriptors refer to record numbers, not byte offsets. The record payload immediately follows the complete descriptor list.

### 4.3 Transfer ID and duplicate control packets

Every packet includes a 64-bit transfer ID. The receiver ignores packets with a different ID and binds the active transfer to the sender endpoint that sent the accepted `FILE_HDR`.

Duplicate control packets are handled idempotently:

- repeated identical `FILE_HDR` -> repeat `FILE_HDR_ACK`, without resetting state;
- repeated `IS_BLAST_OVER` -> recompute and repeat `REC_MISS`;
- repeated `DISCONNECT` during linger -> repeat `DISCONNECT_ACK`.

---

## 5. Run on one Linux machine (development test)

Open three terminals in the project directory.

**Terminal 1 — receiver:**

```bash
mkdir -p received
./receiver 127.0.0.1 9002 received
```

**Terminal 2 — garbler:**

```bash
./garbler 9001 127.0.0.1 9002 2.0 12345
```

The arguments are: local listen port, receiver IP, receiver port, loss percentage, and optional random seed.

**Terminal 3 — sender:**

```bash
./sender 127.0.0.1 9001 ./input.bin received.bin 1024 1000
```

The arguments are: next-hop host, next-hop UDP port, input file, output filename at receiver, record size, and blast size `M`.
If no contents exist in input.bin then we can add data to this file in one of the following ways:
1. write a simple message as the file
```bash
printf 'this is a test file for BLAST protocol\n' > input.bin
```
2. copy a pre-existing file into this location
```bash
cp ~/Downloads/my_document.pdf ./input.bin
```
3. create an arbitrary sized file with random text
```bash
dd if=/dev/urandom of=input.bin bs=1M count=10
```
The sender prints a `RESULT` line. The receiver prints its accepted transfer and final write counters. Stop the garbler with Ctrl-C to print its directional loss statistics.

For a no-loss baseline, bypass the garbler and send directly to the receiver:

```bash
./sender 127.0.0.1 9002 ./input.bin received-direct.bin 1024 1000
```
after transfer we can check that the file was actually sent with the following command
```bash
cmp ./input.bin ./received/received_document.pdf && echo "Files match!"
```
---
## 6. Run between two separate Linux machines

The recommended arrangement is:

- Machine A: receiver
- Machine B: sender and garbler
- Both machines connected to the same LAN, or to a VPN that permits UDP traffic between them

The garbler is placed on the sender's machine so the sender can reach it locally. It forwards packets to the receiver over the network and forwards responses back to the sender.

### 6.1 Find the receiver machine's LAN IP

On the receiver machine (for example, the Raspberry Pi):

```bash
hostname -I
```

Use the IPv4 address assigned to the LAN/Wi-Fi interface, for example `192.168.1.42`. Do not use `127.0.0.1` when communicating between machines: loopback refers only to the current machine.

### 6.2 Start the receiver on Machine A

Create an output directory and bind to all IPv4 interfaces:

```bash
mkdir -p received
./receiver 0.0.0.0 9002 received
```

`0.0.0.0` means the receiver accepts UDP datagrams addressed to any local IPv4 interface. It does not mean that the sender should use `0.0.0.0` as the destination.

If the receiver machine uses UFW, allow the receiver's UDP port:

```bash
sudo ufw allow 9002/udp
sudo ufw status
```

If another firewall is active, create the equivalent inbound UDP rule there. Only open this port on a trusted network for the duration of the experiment.

### 6.3 Start the garbler on Machine B

Replace `RECEIVER_IP` with Machine A's LAN/VPN IPv4 address:

```bash
./garbler 9001 RECEIVER_IP 9002 5.0 12345
```

This binds UDP port 9001 locally and forwards to `RECEIVER_IP:9002`. The 5.0 argument means a configured 5% independent packet-drop probability in each direction.

### 6.4 Run the sender on Machine B

In another terminal on Machine B:

```bash
./sender 127.0.0.1 9001 ./input.bin received_from_machine_A.bin 1024 1000
```

The sender points to the local garbler (`127.0.0.1:9001`). The garbler sends the datagrams to Machine A. The receiver's responses return to the garbler, which forwards them to the sender's remembered UDP endpoint.

### 6.5 Verify the received file

On Machine A:

```bash
cmp ./input.bin ./received/received_from_machine_A.bin
sha256sum ./input.bin ./received/received_from_machine_A.bin
```

The input file must also be available on Machine A for those exact commands; otherwise copy the sender's original file there or compare the two SHA-256 values obtained separately. `cmp` prints nothing and returns status 0 when the files are identical.

### 6.6 No-garbler network baseline

To test plain sender-to-receiver UDP without the loss proxy, skip the garbler and run on Machine B:

```bash
./sender RECEIVER_IP 9002 ./input.bin received_direct.bin 1024 1000
```

This is useful as a baseline before measuring the effect of controlled packet loss.

---

## 7. Raspberry Pi OS + Windows WSL compatibility

**Yes. A Raspberry Pi running Raspberry Pi OS and a partner running Ubuntu (or another Linux distribution) inside WSL can run this project together. You do not need to install the same Linux distribution or use a virtual machine solely to make the C programs compatible.**

The program is compiled separately on each machine. The network protocol uses fixed-width integer fields and network byte order, so it does not depend on both machines having the same CPU architecture or Linux distribution. A Raspberry Pi's ARM CPU and a Windows laptop's x86-64 CPU are both fine.

A practical setup is:

- Raspberry Pi: run `receiver 0.0.0.0 9002 received`.
- WSL: run `garbler 9001 PI_LAN_IP 9002 5.0 12345`.
- WSL: in a second terminal, run `sender 127.0.0.1 9001 input.bin received.bin 1024 1000`.

The WSL process initiates outbound UDP traffic to the Pi. With WSL2's default NAT networking, outbound connectivity is normally available, and the response traffic follows the UDP mapping created by the outbound datagrams. However, Windows Firewall, WSL networking mode, VPN software, and the network between the machines can affect connectivity. Microsoft documents NAT as the default WSL2 networking mode and describes mirrored mode as an alternative with improved LAN connectivity; mirrored mode is available on supported Windows 11 versions. See [Microsoft's WSL networking documentation](https://learn.microsoft.com/en-us/windows/wsl/networking) and [WSL configuration documentation](https://learn.microsoft.com/en-us/windows/wsl/wsl-config).

Recommended troubleshooting order:

1. Confirm the Pi and Windows laptop can reach each other on the same LAN/VPN.
2. On the Pi, confirm `hostname -I` and make sure the sender uses that address, not `127.0.0.1`.
3. Open inbound UDP port 9002 on the Pi's firewall.
4. From WSL, test basic IP reachability to the Pi (for example, `ping PI_LAN_IP`). A failed ping alone does not prove UDP is blocked, because ICMP may be filtered.
5. First run the sender directly to `PI_LAN_IP:9002` with no garbler. Once that works, put the garbler on the WSL machine and send to `127.0.0.1:9001`.
6. If WSL2 NAT or firewall behavior prevents the UDP exchange, try WSL mirrored networking on a supported Windows 11 installation, or use a bridged Linux VM / native Linux machine. Do not change to a VM preemptively; first test the simpler WSL arrangement.

If the two computers are on different networks, being Linux on both sides is not enough: you need a routed path, VPN, or correctly configured UDP port forwarding. A shared LAN or a VPN is the easiest arrangement. Avoid exposing the receiver port to the public Internet for this class project.

---

## 8. Throughput and packet-loss measurements

The sender reports:

- original file size;
- record size and blast size;
- Phase 1 setup time;
- Phase 2 data-phase time;
- end-to-end time including setup and disconnect;
- data-phase goodput and end-to-end goodput;
- initial DATA packet count and repair DATA packet count;
- control packet count and control retries;
- useful payload bytes and total sender-side wire bytes.

The two goodput measures are:

\[
G_{data} = \frac{8F}{T_{data}}, \qquad
G_{e2e} = \frac{8F}{T_{e2e}},
\]

where `F` is the original file size in bytes. The result is reported in decimal Mbit/s (1 Mbit/s = 1,000,000 bit/s).

The garbler reports, separately for sender-to-receiver and receiver-to-sender traffic:

- packets seen;
- packets dropped;
- packets forwarded;
- observed loss percentage;
- packet-type breakdown.

The configured loss percentage is a probability, not a guarantee that the observed percentage in one finite run will be exactly the same. Run multiple trials per loss setting and compute the mean and standard deviation for your report. Use identical file size, record size, `M`, and network placement when comparing settings.

A useful experiment table is:

| Trial | Configured loss | Observed S→R loss | Observed R→S loss | Record size | M | Data goodput |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 0% | ... | ... | 1024 | 1000 | ... |
| 2 | 1% | ... | ... | 1024 | 1000 | ... |
| 3 | 5% | ... | ... | 1024 | 1000 | ... |
| 4 | 10% | ... | ... | 1024 | 1000 | ... |

Plot average data-phase goodput against observed packet-loss rate. Also keep the garbler's directional values: loss in the reverse direction can be especially important because it can drop `FILE_HDR_ACK` or `REC_MISS` control packets.

---

## 9. Known limitations and useful extensions

1. **One transfer per receiver process.** The receiver accepts one active transfer and exits after the linger period. Restart it for each experiment.
2. **IPv4 only.** Address resolution uses `AF_INET`; IPv6 is not implemented.
3. **Independent random loss only.** The garbler does not currently model delay, reordering, corruption, or burst loss.
4. **Large `REC_MISS` datagrams.** A pathological alternating received/missing pattern can create many intervals. For a blast of 10,000 records, up to 5,000 intervals require about 40 KB of interval data. This fits within the IPv4 UDP payload limit, but IP fragmentation may occur and makes the response more fragile. A production-grade extension would paginate `REC_MISS` and include a query/page identifier.
5. **No cryptographic authentication or encryption.** The transfer ID and source endpoint checks are protocol sanity checks, not security against an active attacker.
6. **No adaptive congestion control.** The prototype uses a simple full-blast send/recover loop. Congestion control, pacing, or AIMD should be added only after the required baseline protocol is correct and measured.
7. **No checksum beyond UDP's transport checksum.** For an experiment requiring end-to-end content verification, compare the sender and receiver files with `sha256sum` after transfer.

The first extensions worth considering after the baseline is working are: (i) a bounded/paginated `REC_MISS` format, (ii) configurable timeout and linger values, (iii) delayed/reordered packet injection in the garbler, and (iv) a CSV-producing experiment runner.

---

## 10. Debugging checklist

- `Address already in use`: another receiver/garbler may still be bound to the port. Stop the old process or choose another port.
- Sender repeatedly times out in Phase 1: verify receiver IP/port, receiver process, and inbound UDP firewall rule.
- Transfer works without garbler but not with garbler: check garbler's receiver IP/port and ensure sender points to the garbler's local port.
- Transfer stalls only at high loss: retry limit is 10 and timeout is 500 ms. Reduce loss temporarily to isolate correctness from performance.
- Output file has the expected length but `cmp` fails: inspect receiver's `REC_MISS` / writer-error logs; file length is not proof that all records arrived.
- `cmp` succeeds but throughput is low: inspect retransmission packet counts and directional observed loss before changing the packet size or queue capacities.

