# Exclusive access

## Exclusive access

A target selects `exclusive: none`, `network` or `target`.

| Mode | Behavior |
| --- | --- |
| `none` | No reservation. An admitted access uses ordinary strobes and responses, including OKAY on success. The source still checks the packet limit for a mapped locked INCR, including a WRAP converted to INCR. A cut returns SLVERR without target access. See [Packets](packets.md#packet-shape-rules) |
| `network` | A monitor in the target adapter records reads and checks writes |
| `target` | An AXI target receives AxLOCK and an AHB5 target receives HEXCL. The target handles its own reservations |

Exclusive targets require read and write access and a reaching read/write AXI
initiator or AHB5 initiator with HEXCL. Network monitors support the
[configured target capacities](transactions.md#target-capacity). Exceptions are
TL-UH targets, TL-UL targets with more than one packet context and pipelined
Wishbone targets with several requests in flight.

By default, a network monitor uses the initiator and AxID as the reservation
owner. Each initiator has its own AxID space. An AHB5 initiator uses its
HMASTER in place of the AxID. Set `exclusive_owner_flags` to
use distinct transport user flags as the owner instead. Each reaching
initiator drives these flags. Target monitors require this field.

For an AHB5 exclusive write to succeed with a network monitor, HADDR,
HSIZE, HPROT, HBURST, HMASTER and HNONSEC must match the exclusive read.
This includes the distinction between SINGLE and INCR. A larger reservation
granule extends the range that other writes can clear. It does not allow a
different address or size in the pair.

Set `exclusive_monitor` on a network target to configure its reservation table.

| Field | Meaning | Default |
| --- | --- | --- |
| `reservations` | Entries from 1 to the number of owner values, capped at 16 | The upper bound |
| `granule_bytes` | Round the reserved region out to a power of two from 1 to 128 bytes | 1 byte |

A matching exclusive write reaches the target and reports EXOKAY when
successful. An unmatched exclusive write reports OKAY when answered. Before
expiry, AXI targets receive zero
WSTRB and WDATA. APB and AHB targets receive no transfer. An overlapping
ordinary write clears affected reservations.

The monitor checks the overlap on the write as it reaches the target. When the
[packetizer](packets.md#packet-shape-rules) packs narrow beats,
each packed transfer covers its aligned bytes. So a write can
clear a reservation on bytes that its strobes leave out.

For example, if three beats for bytes `0x41` to `0x43` reach the monitor as
one aligned four-byte transfer, they clear a reservation for byte `0x40`. The
next exclusive write of that reservation then
fails. The cleared range always covers the written bytes. So an exclusive
write never succeeds when a write to its bytes reached the target after its
exclusive read.

Monitor capacity can evict reservations. An exclusive read records into the
entry that its owner already has, otherwise into the lowest free entry. When
every entry is in use, it replaces the entry that a 5-bit LFSR selects
(polynomial `x^5 + x^3 + 1`, value modulo the entry count). The LFSR runs on
every clock edge, so the choice does not follow the order of the reads.

The target port tests an exclusive write once, when its first data beat or
its address enters the port, whichever is first. An entry that an exclusive
read takes after that does not change the result of the write.

Timeout behavior still applies to exclusive traffic. With a network monitor,
reservation rules continue even after target failure. With a target monitor, no
new access reaches the failed target.

## Target monitor IDs

An exclusive read can still have a matching write after the last read beat.
Even a target with one outstanding request can have reservations for several
initiator IDs. The low bits of the target ID select the flow as usual.

An owner is an initiator, its AxID and the value of each owner flag that can
change at that initiator. A flag set to 0 or 1 at an initiator does not change
there. An AHB5 initiator has no AxID. If several managers share one AHB5 port,
connect an owner flag to a HAUSER bit that differs between them. Otherwise the
target sees them as one owner.

If the owner flags can identify more than one initiator and AxID pair,
`definition.target_ids.ports` lists the exclusive encoding for that port.

| Exclusive policy | Bits above the flow |
| --- | --- |
| `source_and_id` | The low `axid_bits` bits hold the initiator AxID. The remaining bits hold the initiator index from `sources`. Both directions use the same index. If a flag changes at an initiator, `flags` gives its bit for that initiator and `index_lsb` gives the lowest bit of the index. |
| `checked_owner_flags` | The port is too narrow for the full key. The first owner flag in name order occupies the top bit. The remaining flags follow in order, then zeros. |
| No exclusive policy | Owner flags in the same positions. |

`source_and_id` needs a port with room for the flow bits, the initiator index
and the largest sum of AxID width and changing flags at one initiator. Set
`id_width` on the target to at least this sum to avoid the table and the wait
that follow. An omitted `id_width` does not count changing flags.

Remove owner flags that only copy AxID bits. The network adds the AxID itself,
so such flags only make the key wider. At least one owner flag must remain. A
flag that is constant at each initiator needs no extra ID bit.

For `checked_owner_flags`, the outlet remembers the reader of a shared ID in a
reader table. It indexes up to 16 entries with the top four owner bits or all
owner bits when fewer are present. A later read can displace a reservation in
the same entry. When the port accepts an exclusive read, it records the owner
and holds the entry invalid. The entry becomes valid only after every beat of
that read returns EXOKAY from the target. If any beat returns another response,
or the read fails or times out, the entry stays invalid. An exclusive write of
that owner then returns OKAY and does not reach the target. Use ordinary writes
for an address without exclusive support.

The outlet compares the full target ID with all owner flags, the initiator and
the AxID before sending an exclusive write. A displaced write completes locally
with OKAY and sends no write to the target. An exclusive write can also
complete this way if its initiator sent an exclusive read with the same AxID
after it started the write. The write then reports OKAY, and the initiator
retries the sequence as usual. Ordinary requests use their usual
ID encoding and leave these entries alone. The target still checks the address
and intervening writes.

With `checked_owner_flags`, a new exclusive read waits in these cases:

| The read waits for | Reason |
| --- | --- |
| B of an exclusive write in the same table entry | After accepting the write address, the target can still be waiting for data before it checks the monitor. A read with the same target ID in that interval can restore a reservation that another write cleared. Two target IDs in one entry can also wait for each other. |
| The last data beat of any earlier exclusive read at the port | A port has one exclusive read in flight, whatever its owner. |
| An exclusive write that is still entering the port | The outlet compares that write with the table first. |

This applies to both shared and separate read and write paths. Ordinary
requests do not wait for these reasons, but a request behind a stalled
exclusive read can also wait.

In a simulation two AXI4 initiators each ran four exclusive sequences at a time
against a target with a latency of 6 cycles. 1600 sequences took 16419 cycles
with `checked_owner_flags` and 6801 cycles with `source_and_id`. A run with
ordinary traffic only took the same number of cycles with both.

The wait for B ends only after the target takes the write data and responds. An
initiator must supply the data of an exclusive write without waiting for
another exclusive read at this target. It must also not wait for its own read
response, because that read can stand behind the waiting exclusive read. This
holds for [separate paths](read-write-paths.md) too.

Two owners that share a table entry can displace each other on every attempt if
they retry at the same pace. Neither write then succeeds. Give the port enough
`id_width`, or wait a random time before each retry, up to at least the time
between the read and its write. A fixed delay does not help.

An initiator can abandon a reservation. The outlet does not wait for a
future write before accepting another exclusive read. The initiator must
complete the read before starting its matching write. See Arm IHI 0022H,
sections A7.2.1 to A7.2.4, for exclusive sequencing and monitor checks, and
section A3.3.1 for write response dependencies.

## Exclusive shape and monitor rules

An exclusive access to a supporting target requires 1, 2, 4, 8 or 16 beats and
address alignment to total bytes. FIXED is rejected. Total bytes must fit 128
bytes, the target packet limit and its mapping window. These size and alignment
rules follow AMBA AXI (IHI 0022E, section A7.2.4). The 16-entry reservation cap
bounds associative monitor lookup to a four-bit index.

APB3 and APB2 exclusive beats need at least four bytes. An AHB5 target with its
own monitor takes one beat of at most one target word. See
[AHB5 exclusive transfers](ahb5.md#ahb5-exclusive-transfers).

Invalid shapes return SLVERR without target access. An AXI target that handles
its own reservations also requires at most 16 beats after width conversion. An
exclusive converted WRAP of more than 16 target words is refused because it
requires pieces. NocLoom does not check AxCACHE. The system must route exclusive
accesses through the monitor.

For network monitors with owner flags, the first name in lexical order
supplies the low owner bit.
An exclusive write can match a read with another AxID if the flag values
match. AXI4-Lite initiators and initiators with only one direction have no
effective exclusive access.

At a network monitor, an exclusive read replaces its owner's reservation at
request acceptance,
regardless of its eventual response. Successful read beats report EXOKAY.
Matching exclusive writes report EXOKAY or the target error. Any write that
reaches the target, including a write prevented only by timeout, clears
overlapping reservations, including its own. An unmatched exclusive write
neither clears nor blocks reservations.

An exclusive read overlapping an in-flight write reports EXOKAY but creates no
reservation and leaves its owner's earlier reservation intact. A write is in
flight until its B leaves the target adapter, or arrives from a multi-burst AXI
target.

Only writes through the network are visible. A target with another write path
needs its own monitor. Target-domain reset clears reservations, but
initiator-domain reset alone leaves them.

With a target monitor, owner bits above the
[flow](network.md) field must fit the target ID port. An AHB5 target carries
the owner bits at the top of HMASTER instead. An exclusive EXOKAY returns
EXOKAY. An AXI target's EXOKAY for a normal access returns SLVERR. Normal and
exclusive accesses can share a target ID.

Without exclusive support, an admitted write follows ordinary strobe and error
rules. A successful write returns OKAY, so a retry loop can repeat the write.

## Exclusive writes after timeout

With a network monitor after timeout, unmatched exclusive writes return OKAY
only with `on_expiry: error`. Otherwise they remain unanswered.

With a target monitor after timeout, `on_expiry: error` returns SLVERR for an
exclusive write, or OKAY if the reader table has no matching entry. The table
has no match if the exclusive read did not finish with EXOKAY, or if another
owner displaced its entry. The network never returns EXOKAY for a write that
arrives after timeout, and the target does not receive that write.
An exclusive write whose address the network already offered to the target
can still complete there after its SLVERR response. `on_expiry: report`
returns no response.

## Cache attributes

Use the same AxCACHE value for both requests in an exclusive pair.
When an AXI4 or AXI5 target handles the exclusive access, the target
receives the four incoming cache bits unchanged on both channels. This
applies even if the target has a custom cache mapping. The interconnect
does not compare the two requests or repair a mismatch at the initiator.

For example, an exclusive read and write with AxCACHE `0xa` both reach
the monitor with `0xa`. With the ordinary [AMBA mapping](user-signals.md),
the same input produces ARCACHE `0xa` and AWCACHE `0xe`.

An AXI3 target handling an exclusive access keeps only the mapped
bufferable bit. When the network handles the exclusive access, it sends
ordinary requests to the target and applies the configured mapping.

## Interaction with atomic transactions

An [AXI5 atomic transaction](axi5-atomic.md) that reaches a target with
`exclusive: network` clears overlapping reservations when it writes to the
target. On a target with `atomic: target`, every atomic transaction counts as a
write of its whole container. The network does not observe the target's internal
outcome. On a target with `atomic: network`, the transaction clears reservations
only when its write phase runs, so a non-matching AtomicCompare leaves
reservations intact.
