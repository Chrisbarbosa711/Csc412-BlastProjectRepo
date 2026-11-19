# BLAST: reliable file transfer over UDP (Linux C)
`THIS IS TO BE DELETED LATER: the readme is still under development, we plan to add more stuff to it for detail, additionally I plan to change the FSM_DESIGN file significantly and write down things that are important for the report`

This project develops and outlines the implementation of the three-phase BLAST protocol. It is intended to run between **two separate Linux machines** and to support controlled packet-loss experiments through a separate UDP garbler.

---

## 1. signature of the project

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

### Build dependencies/requirements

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

## 3. Run on one Linux machine (development test)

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
## 4. Run between two separate Linux machines

The recommended arrangement is:

- Machine A: receiver
- Machine B: sender and garbler
- Both machines connected to the same LAN, or to a VPN that permits UDP traffic between them

The garbler is placed on the sender's machine so the sender can reach it locally. It forwards packets to the receiver over the network and forwards responses back to the sender.

### 4.1 Find the receiver machine's LAN IP

On the receiver machine (for example, the Raspberry Pi):

```bash
hostname -I
```

Use the IPv4 address assigned to the LAN/Wi-Fi interface, for example `192.168.1.42`. Do not use `127.0.0.1` when communicating between machines: loopback refers only to the current machine.

### 4.2 Start the receiver on Machine A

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

### 4.3 Start the garbler on Machine B

Replace `RECEIVER_IP` with Machine A's LAN/VPN IPv4 address:

```bash
./garbler 9001 RECEIVER_IP 9002 5.0 12345
```

This binds UDP port 9001 locally and forwards to `RECEIVER_IP:9002`. The 5.0 argument means a configured 5% independent packet-drop probability in each direction.

### 4.4 Run the sender on Machine B

In another terminal on Machine B:

```bash
./sender 127.0.0.1 9001 ./input.bin received_from_machine_A.bin 1024 1000
```

The sender points to the local garbler (`127.0.0.1:9001`). The garbler sends the datagrams to Machine A. The receiver's responses return to the garbler, which forwards them to the sender's remembered UDP endpoint.

### 4.5 Verify the received file

On Machine A:

```bash
cmp ./input.bin ./received/received_from_machine_A.bin
sha256sum ./input.bin ./received/received_from_machine_A.bin
```

The input file must also be available on Machine A for those exact commands; otherwise copy the sender's original file there or compare the two SHA-256 values obtained separately. `cmp` prints nothing and returns status 0 when the files are identical.

### 4.6 No-garbler network baseline

To test plain sender-to-receiver UDP without the loss proxy, skip the garbler and run on Machine B:

```bash
./sender RECEIVER_IP 9002 ./input.bin received_direct.bin 1024 1000
```

This is useful to use as a baseline before we measure the effect of controlled packet loss with the garbler. 
**TO BE ADDED IS THE RUNNING DETAILS BETWEEN TWO DEVICES**

---

## 5. Throughput and packet-loss measurements (built in data return from protocol)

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

The garbler reports, separately for sender-to-receiver and receiver-to-sender traffic:

- packets seen;
- packets dropped;
- packets forwarded;
- observed loss percentage;
- packet-type breakdown.
test can be seen explicitly detailed in the report (**STILL NEEDS TO BE DONE more in depth**)
---
## 6. references and sources used for the project implementation
beyond the course project handout which explicitly defines the project in detail (of course was a big help) we found the following sources very helpful with the coding and theoretical design of the protocol:
1. Kurose and Ross, Computer Networking: A Top-Down Approach (specifically chapter 3)
2. Stevens, Fenner, and Rudoff, UNIX Network Programming (UDP design and sockets in C)
3. RFC editor notes and documentation: RFC 768: User Datagram Protocol, RFC 8085: UDP Usage Guidelines, RFC 8095: Transport Protocols and Congestion Control (all were essential for the usage of UDP sockets and design of the main files sender.c, reciever.c)
4. udp(7) — Linux UDP manual (specifically writing UDP communication to work over Linux machines)
5. Beej's Guide to Network Programming (very helpful for putting all the files together and define a proper pipeline for real communication)
6. xtellect/blast — GitHub repository (repo with very similar project that was essential for design of the payload and message formmat)

