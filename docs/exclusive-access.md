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

Timeout behavior still applies to exclusive traffic. With a network monitor,
reservation rules continue even after target failure. With a target monitor, no
new access reaches the failed target.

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

With owner flags, the first name in lexical order supplies the low owner bit.
An exclusive write can match a read with another AxID if the flag values
match. AXI4-Lite initiators and initiators with only one direction have no
effective exclusive access.

An exclusive read replaces its owner's reservation at request acceptance,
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

With a network monitor after timeout, unmatched exclusive writes return OKAY
only with `on_expiry: error`. Otherwise they remain unanswered. With a target
monitor after timeout, `on_expiry: error` returns SLVERR without EXOKAY, while
`on_expiry: report` returns no response.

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
