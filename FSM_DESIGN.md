# BLAST finite-state-machine design
---
The purpose of this document is to describe the state machines implemented for the structural development of `sender.c` and `receiver.c`. The states are protocol states; any variable counters/flags are internal state objects, not separate states.

As given in the FSM_net_ptl.pdf document we discussed in class, we describe a transition from one state to another by:

```text
+ event / - action(s) -> next state
```

The `+` denotes an event that the protocol entity observes. The `-` denotes an action that it performs as a result and/or in tandom with the occurrance of the event.
In the rest of the document, we describe the FSM design for each phase (sender and receiver) by showing the FSM table representation, the diagrams themselves can be found in the report for the project

---
## 1. Sender Phase 1 — connection setup

States:

- `INIT`
- `WAIT_FOR_ACK`
- `ESTABLISHED_CONN`
- `ABORT/NEGOTIATE`

| Current state | Event(s) | Action(s) | Next state |
|---|---|---|---|
| `INIT` | `START` | Construct and send `FILE_HDR`; start timer | `WAIT_FOR_ACK` |
| `WAIT_FOR_ACK` | Received `FILE_HDR_ACK` | Validate `FILE_HDR_ACK` ; stop timer | `ESTABLISHED_CONN` |
| `WAIT_FOR_ACK` | Received `FILE_HDR_ACK` | receiver rejected `FILE_HDR` | `ABORT/NEGOTIATE` |
| `WAIT_FOR_ACK` | TIMEOUT | FAILURE | `ABORT/NEGOTIATE` |
| `WAIT_FOR_ACK` | TIMEOUT (within retry limit) | send `FILE_HDR`; start timer | `WAIT_FOR_ACK` |
| `ABORT/NEGOTIATE` | construct `FILE_HDR` (modified from receivers message) | send `FILE_HDR`; start timer | `WAIT_FOR_ACK` |

**NOTE**: The receiver may have accepted a header even if the ACK was lost. Therefore, a retry must be byte-for-byte equivalent at the semantic level and must not cause the receiver to truncate the output file or clear its bitmap a second time (this will be used in the implementation for consistent messaging).

## 2. Receiver Phase 1 — setup and header acknowledgement

States:
- `LISTEN`
- `ACTIVE`
- `REJECT`

| Current state | Event | Action | Next state |
|---|---|---|---|
| `LISTEN` | Valid `FILE_HDR` | Validate parameters (size, record size, M); create output file; allocate zeroed bitmap; remember transfer ID and peer endpoint; send `FILE_HDR_ACK` | `ACTIVE` |
| `LISTEN` | Invalid `FILE_HDR` | Send `ERROR`; leave receiver idle | `LISTEN` |
| `ACTIVE` | Exact duplicate `FILE_HDR` from same peer and transfer ID | Resend `FILE_HDR_ACK`; do not reset file/bitmap | `ACTIVE` |
| `ACTIVE` | Conflicting header or new transfer | Send `ERROR`; preserve active transfer | `ACTIVE` |

The implementation supports one active transfer per receiver process. Restart the receiver for another transfer.

## 3. Sender Phase 2 — blast transmission and selective repair

States:

- `PREP_BLAST`
- `SEND_REC_DATA`
- `WAIT_REC_MISS`
- `SEND_REPAIRS`
- `CURR_BLAST_COMPLETE`
- `ABORT`
- `END_TRANS`

Internal State Objects:

- `blast_st`, `blast_end`: inclusive record-number interval for the current blast;
- `rec_count`: difference between (# of records in BLAST) - (# of records recieved thus far);
- `BLAST_count`: comparison between current BLAST id and BLAST id of last BLAST;
- `REC_MISS_flag`: has value 0 when REC_MISS is nonempty, else is 1.
- `BLAST_done`: has value 0 when we have more records to send in current BLAST, else value is 1;

| Current state | Event | Action | Next state |
|---|---|---|---|
| `PREP_BLAST` | START | Get_BLAST_data | `PREP_BLAST` |
| `PREP_BLAST` | rec_count != 0 | Choose the next interval containing at most `M` records | `SEND_REC_DATA` |
| `SEND_REC_DATA` | rec_count != 0 | Send_data; Choose the next interval containing at most `M` records | `SEND_REC_DATA` |
| `SEND_REC_DATA` | rec_count = 0 | Send `IS_BLAST_OVER(blast_st,blast_end)`; start timer | `SEND_REC_DATA` |
| `WAIT_REC_MISS` | TIMEOUT (within retry limit) | Send `IS_BLAST_OVER(blast_st,blast_end)`; start timer | `WAIT_REC_MISS` |
| `WAIT_REC_MISS` | Receive `REC_MISS` | REC_MISS_flag = 0; Save missing data; Stop timer | `SEND_REPAIRS` |
| `WAIT_REC_MISS` | Receive `REC_MISS` | REC_MISS_flag = 1; BLAST_done = 1; Stop timer | `CURR_BLAST_COMPLETE` |
| `WAIT_REC_MISS` | TIMEOUT | FAILURE | `ABORT` |
| `SEND_REPAIRS` | Repairs done | Send `IS_BLAST_OVER(blast_st,blast_end)`; Start timer | `WAIT_REC_MISS` |
| `CURR_BLAST_COMPLETE` | BLAST_count != 0 | Get_BLAST_data | `PREP_BLAST` |
| `CURR_BLAST_COMPLETE` | BLAST_count = 0 | Prepare disconnect message | `END_TRANS` |

The sender never advances to a new blast merely because it finished sending the initial DATA packets. It advances only after an empty `REC_MISS` is received, the BLAST_done flag is 1, and BLAST_count is not 0.

## 4. Receiver Phase 2 — receiving records and reporting gaps

States:
- `R2_ACTIVE`
- `R2_SEND_MISS`

| Current state | Event | Action | Next state |
|---|---|---|---|
| `R2_ACTIVE` | Valid `DATA` datagram | Validate blast range, segment list, record count, and payload length; enqueue each record | `R2_ACTIVE` |
| `R2_ACTIVE` | Writer thread completes `pwrite()` | Set that record's bitmap bit; update counters | `R2_ACTIVE` |
| `R2_ACTIVE` | Invalid `DATA` datagram | Discard and log it | `R2_ACTIVE` |
| `R2_ACTIVE` | Valid `IS_BLAST_OVER(a,b)` | Drain writer queue; scan bitmap `[a,b]` | `R2_SEND_MISS` |
| `R2_SEND_MISS` | Missing records found | Send `REC_MISS` | `R2_ACTIVE` |
| `R2_SEND_MISS` | No missing records | Send Empty `REC_MISS` | `R2_ACTIVE` |
The writer thread may still be processing records when the UDP thread receives `IS_BLAST_OVER`. The receiver therefore drains the queue before it scans the bitmap. This ensures that the response reflects completed disk writes, not merely datagrams copied into memory.

## 5. Phase 3 — disconnect (for sender and receiver)

States:

- `LINGER`
- `CONN_CLOSED`

| Current state | Event | Action | Next state |
|---|---|---|---|
| `LINGER` | Disconnect-sender | Send `DISCONNECT`; start linger timer | `LINGER` |
| `LINGER` | Disconnect-receiver | Send `DISCONNECT_ACK` | `LINGER` |
| `LINGER` | | Send `IS_BLAST_OVER(blast_st,blast_end)` (retransmission); ignore | `LINGER` |
| `LINGER` | | Send REC_MISS (retransmission); ignore | `LINGER` |
| `LINGER` | Linger TIMEOUT | close receiver output file | `CONN_CLOSED` |

`DISCONNECT_ACK` is a small implementation addition that makes the final exchange observable and retryable, we thought this would allow for more consistent communication sessions.

## 6. Receiver Internal State Variables (Phase 2)

While the receiver does not have multiple protocol states during Phase 2 (it remains in `ACTIVE`), it relies on internal state variables to track data:

- `writer_queue`: A bounded queue holding records waiting to be written to disk.
- `bitmap`: An array where each bit represents a record; `0` means missing/not written, `1` means successfully written.
- `peer_endpoint`: The IP address and port of the active sender.
- `xid`: The unique Transfer ID for the current session.

## 7. Core Happens-Before relation

**Blast completion:** the sender advances beyond `[BLAST_st,BLAST_end]` only after receiving an empty `REC_MISS` for `[BLAST_st,BLAST_end]`.
$BLAST_0 to BLAST_{i-1}$ is transmitted -> $BLAST_i$ is transmitted
