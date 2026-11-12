# BLAST finite-state-machine design

This document describes the state machines implemented by `sender.c` and `receiver.c`. The states are protocol states; counters such as the current retry number and variables such as `blast_start` are state data, not separate states.

A transition is written as:

```text
+ event / - action(s) -> next state
```

The `+` denotes an event that the protocol entity observes. The `-` denotes an action that it performs. A timeout is an event generated when a timer expires while the entity is waiting for a response.

## 1. Sender Phase 1 — connection setup

States:

- `S1_INIT`
- `S1_WAIT_FILE_HDR_ACK`
- `S1_ESTABLISHED`
- `S1_ABORT`

| Current state | Event | Action | Next state |
|---|---|---|---|
| `S1_INIT` | `START` | Construct and send `FILE_HDR`; start timeout | `S1_WAIT_FILE_HDR_ACK` |
| `S1_WAIT_FILE_HDR_ACK` | matching successful `FILE_HDR_ACK` | Validate accepted record size and `M`; stop timer | `S1_ESTABLISHED` |
| `S1_WAIT_FILE_HDR_ACK` | `FILE_HDR_ACK` with rejection status | Report receiver rejection | `S1_ABORT` |
| `S1_WAIT_FILE_HDR_ACK` | timeout and retries remain | Resend the identical `FILE_HDR`; restart timer | `S1_WAIT_FILE_HDR_ACK` |
| `S1_WAIT_FILE_HDR_ACK` | timeout and retries exhausted | Report setup failure | `S1_ABORT` |

The receiver may have accepted a header even if the ACK was lost. Therefore, a retry must be byte-for-byte equivalent at the semantic level and must not cause the receiver to truncate the output file or clear its bitmap a second time.

## 2. Receiver Phase 1 — setup and header acknowledgement

States:

- `R1_LISTEN`
- `R2_ACTIVE`

| Current state | Event | Action | Next state |
|---|---|---|---|
| `R1_LISTEN` | valid `FILE_HDR` | Validate filename, size, record size, and `M`; create output file; allocate zeroed bitmap; remember transfer ID and peer endpoint; send `FILE_HDR_ACK` | `R2_ACTIVE` |
| `R1_LISTEN` | invalid `FILE_HDR` | Send `ERROR`; leave receiver idle | `R1_LISTEN` |
| `R2_ACTIVE` | exact duplicate `FILE_HDR` from same peer and transfer ID | Resend `FILE_HDR_ACK`; do not reset file/bitmap | `R2_ACTIVE` |
| `R2_ACTIVE` | different transfer or conflicting header | Send `ERROR`; preserve active transfer | `R2_ACTIVE` |

The implementation supports one active transfer per receiver process. Restart the receiver for another transfer.

## 3. Sender Phase 2 — blast transmission and selective repair

States:

- `S2_PREPARE_BLAST`
- `S2_SEND_INITIAL_DATA`
- `S2_WAIT_REC_MISS`
- `S2_SEND_REPAIRS`
- `S2_BLAST_COMPLETE`
- `S2_ABORT`

State data:

- `blast_start`, `blast_end`: inclusive record-number interval for the current blast;
- `retry_count`: number of timed-out `IS_BLAST_OVER` queries;
- `missing[]`: the inclusive intervals received in `REC_MISS`.

| Current state | Event | Action | Next state |
|---|---|---|---|
| `S2_PREPARE_BLAST` | records remain | Choose the next interval containing at most `M` records | `S2_SEND_INITIAL_DATA` |
| `S2_SEND_INITIAL_DATA` | all records in the interval have been sent | Send `IS_BLAST_OVER(blast_start,blast_end)`; start timer | `S2_WAIT_REC_MISS` |
| `S2_WAIT_REC_MISS` | valid nonempty `REC_MISS` | Save missing intervals; stop timer | `S2_SEND_REPAIRS` |
| `S2_WAIT_REC_MISS` | valid empty `REC_MISS` | Stop timer; mark this blast complete | `S2_BLAST_COMPLETE` |
| `S2_WAIT_REC_MISS` | timeout and retries remain | Resend the same `IS_BLAST_OVER`; restart timer | `S2_WAIT_REC_MISS` |
| `S2_WAIT_REC_MISS` | timeout and retries exhausted | Report transfer failure | `S2_ABORT` |
| `S2_SEND_REPAIRS` | all requested intervals retransmitted | Send `IS_BLAST_OVER` again; start timer | `S2_WAIT_REC_MISS` |
| `S2_BLAST_COMPLETE` | records remain | Advance to the next blast | `S2_PREPARE_BLAST` |
| `S2_BLAST_COMPLETE` | no records remain | Begin Phase 3 | `S3_SEND_DISCONNECT` |

The sender never advances to a new blast merely because it finished sending the initial DATA packets. It advances only after an empty `REC_MISS` for the exact current blast interval.

## 4. Receiver Phase 2 — receiving records and reporting gaps

State: `R2_ACTIVE`.

| Current state | Event | Action | Next state |
|---|---|---|---|
| `R2_ACTIVE` | valid DATA datagram | Validate blast range, segment list, record count, and payload length; enqueue each record | `R2_ACTIVE` |
| `R2_ACTIVE` | writer thread completes `pwrite()` | Set that record's bitmap bit; update counters | `R2_ACTIVE` |
| `R2_ACTIVE` | writer thread's `pwrite()` fails | Leave the bit clear; record the write error | `R2_ACTIVE` |
| `R2_ACTIVE` | invalid DATA datagram | Discard and log it | `R2_ACTIVE` |
| `R2_ACTIVE` | valid `IS_BLAST_OVER(a,b)` | Wait for queued writes to drain; scan bitmap `[a,b]`; send `REC_MISS` | `R2_ACTIVE` |

The writer thread may still be processing records when the UDP thread receives `IS_BLAST_OVER`. The receiver therefore drains the queue before it scans the bitmap. This ensures that the response reflects completed disk writes, not merely datagrams copied into memory.

## 5. Sender Phase 3 — disconnect

States:

- `S3_SEND_DISCONNECT`
- `S3_WAIT_DISCONNECT_ACK`
- `S3_CLOSED`
- `S3_UNCONFIRMED`

| Current state | Event | Action | Next state |
|---|---|---|---|
| `S3_SEND_DISCONNECT` | `START` | Send `DISCONNECT`; start timer | `S3_WAIT_DISCONNECT_ACK` |
| `S3_WAIT_DISCONNECT_ACK` | matching `DISCONNECT_ACK` | Stop timer; close sender resources | `S3_CLOSED` |
| `S3_WAIT_DISCONNECT_ACK` | timeout and retries remain | Resend `DISCONNECT`; restart timer | `S3_WAIT_DISCONNECT_ACK` |
| `S3_WAIT_DISCONNECT_ACK` | timeout and retries exhausted | Report that file data was acknowledged but disconnect was not confirmed | `S3_UNCONFIRMED` |

`DISCONNECT_ACK` is a small implementation addition that makes the final exchange observable and retryable. The handout requires the sender to disconnect and the receiver to linger; it does not prescribe a particular name or layout for this final acknowledgement.

## 6. Receiver Phase 3 — linger

States:

- `R3_LINGER`
- `R3_CLOSED`

| Current state | Event | Action | Next state |
|---|---|---|---|
| `R3_LINGER` | duplicate `DISCONNECT` from active peer | Resend `DISCONNECT_ACK` | `R3_LINGER` |
| `R3_LINGER` | duplicate valid `IS_BLAST_OVER(a,b)` | Recompute and resend `REC_MISS` (empty if all records are present) | `R3_LINGER` |
| `R3_LINGER` | linger timer expires | Close output file; free bitmap and queues; close socket | `R3_CLOSED` |

## 7. Core correctness invariants

1. **Blast completion:** the sender advances beyond `[a,b]` only after receiving an empty `REC_MISS` for `[a,b]`.
2. **Successful-write bitmap:** a receiver bit is set only after the complete record has been successfully written to disk.
3. **Write-before-query:** the receiver drains its pending writer queue before constructing a `REC_MISS` response.
4. **Idempotent setup:** a duplicate matching `FILE_HDR` repeats the ACK without resetting receiver state.
5. **Idempotent query:** a duplicate `IS_BLAST_OVER` recomputes the current missing list; it does not mutate the file.
6. **Idempotent close:** a duplicate `DISCONNECT` during linger repeats the ACK.
7. **Transfer isolation:** every packet must carry the active transfer ID and come from the peer endpoint associated with the accepted header.
8. **Inclusive intervals:** all record intervals are 1-based and inclusive at both endpoints.
9. **Bitmap authority:** file length is not treated as evidence that every record was received.
10. **Bounded buffering:** producer/consumer queues have fixed capacities, so memory use does not scale with file size.
