# AHB-Lite and AHB5

## AHB-Lite initiators

An external AHB-Lite manager drives this initiator. The initiator port acts as
its subordinate. HREADY is an input that samples the address phase. With one
manager and one subordinate, connect HREADY to HREADYOUT. The response is
one-bit HRESP.

| Input transfer | Network behavior |
| --- | --- |
| SINGLE | One transfer of HSIZE at HADDR |
| INCR4, INCR8, INCR16 | An INCR piece of that length |
| WRAP4, WRAP8, WRAP16 | A WRAP piece of that length |
| Undefined INCR | One piece for each transfer committed to its data phase |

A piece starts in its first data phase. If a manager ends a fixed length piece
early, unused write beats have zero strobes and unused read results are
discarded. Undefined INCR never reads ahead of committed transfers. Each piece
stays within the 1 KiB boundary required by AMBA AHB (IHI 0033A, section 3.5)
so no single burst crosses the 1 KiB minimum slave footprint. BUSY retains an
unfinished burst.

Bufferable AHB-Lite writes complete as their data enters the network. Other
AHB-Lite writes wait for the piece's response. Failed reads and writes that
wait return two-cycle ERROR. The manager can cancel or continue the burst.

Requests are Non-secure. Locked transfers, an HSIZE wider than the bus and
narrow non-SINGLE bursts return ERROR without target access. AHB5 signals,
multi-manager arbitration, RETRY and SPLIT responses are not available on this
input.

Its address width is at least 12 bits. It rejects ID, length, access and
narrow-burst configuration, and changes to its port pipes.

## AHB-Lite initiator ordering

IDLE and BUSY outside a data phase complete without wait states. A piece waits
in its first data phase until the network accepts it. Ending an undefined INCR
waits only for its committed transfer before starting another data phase. HRDATA
is valid only on successful read completion.

With target `attributes: amba`, HPROT bits 3:2 select the cache values below.

| HPROT[3:2] | ARCACHE | AWCACHE |
| --- | --- | --- |
| `00` | `0000` | `0000` |
| `01` | `0001` | `0001` |
| `10` | `1010` | `0110` |
| `11` | `1011` | `0111` |

AxPROT is `{~HPROT[0], 1, HPROT[1]}`. AxID is zero. AxLOCK is AHB5 HEXCL, or
zero. A request waits for earlier write responses, so reads observe earlier
bufferable writes.

Writes that complete early discard target errors. Writes that wait for the
response report the accumulated error on the piece's last beat. Holding BUSY
inside a write holds its request path.

An AHB initiator rejects pair packet-limit overrides and any capacity above one.
An `ahb_lite` initiator has no AHB5 security or manager-ID ports. Common reset
cancels its burst, and the external manager must restart it.

## Dedicated AHB targets

| Field | Behavior |
| --- | --- |
| `undefined_length_bursts: true` | Permit INCR. This is the default |
| `undefined_length_bursts: false` | Split undefined INCR reads into INCR16, INCR8, INCR4 and SINGLE blocks. Keep WRAP reads. Writes use SINGLE |
| `hresp_width: 1` | AMBA 3 AHB-Lite ERROR and OKAY |
| `hresp_width: 2` | AMBA 2 responses. ERROR fails. RETRY and SPLIT cancel the next address and fail the current packet |

Partial-write shaping and response handling follow the
[transfer rules](#ahb-target-transfers).

## Target ready connections

Target port names use `nl_t_<target>_<signal>`. Multiple target flows add
`_<flow>` after the signal name.

| Network target port | Direction at network | External slave connection |
| --- | --- | --- |
| `hreadyout` | Input | Slave HREADYOUT, or the data-phase response multiplexor output |
| `hready` | Output | Slave HREADY input |

With one slave, connect its HREADYOUT to `hreadyout` and `hready` to its HREADY.
With several slaves on one port set, decode HSEL for each slave and select
HREADYOUT, HRDATA and HRESP using the accepted address phase. Feed the selected
response into the network and distribute `hready` to every slave.

With multiple target flows, the adapter selects `hreadyout_<flow>` for the
current data-phase flow. It records that flow when its address phase is
accepted. It broadcasts the selected ready value on every `hready_<flow>`.
With no data-phase flow selected, the selected ready value is high.
During common reset, `hready` follows HREADYOUT and HTRANS is IDLE.

These connections follow the slave and multiplexor signals in
[AMBA 3 AHB-Lite, IHI 0033A, sections 2.3 and 2.5](https://documentation-service.arm.com/static/5f914801f86e16515cdc2a27).

## AHB target transfers

| Packet | Bus shape |
| --- | --- |
| Reads of 4, 8 or 16 beats of at least 32 bits | Matching INCR or WRAP |
| One-beat reads, two-beat WRAP reads, and byte or halfword reads | SINGLE |
| WRAP reads past the mapping window end, and 2 KiB WRAP16 reads | SINGLE |
| Other reads of at least 32 bits, and INCR reads across a boundary or window end | Undefined INCR |
| Multi-beat incrementing writes of at least 32 bits | Undefined INCR, or SINGLE when undefined bursts are disabled |
| Single-beat, byte, halfword and WRAP writes | SINGLE |

Undefined INCR restarts with NONSEQ at each 1 KiB boundary.

Missing data or response space holds BUSY inside a burst. A ready next packet
follows directly. Otherwise the bus becomes IDLE.

With continuous supply and no waits, transfers sustain one per cycle within a
burst. Consecutive single writes have at most two cycles between NONSEQ
transfers. INCR4 reads sustain at least 80% occupancy across packet boundaries.
Network arbitration, capacity, conversion and stalls can reduce these target
adapter rates.

The target adapter can retain two read responses, including issued bus
transfers, and one write word besides HWDATA. A completing write address can
accept its successor word in that cycle, so network ready can follow HREADY.
Other target inputs do not directly drive network outputs.

For a burst, HSIZE follows the arriving beat size. HADDR aligns to HSIZE.
Single and FIXED reads cover the start address through the size-container end
with the largest aligned transfers that fit. Their combined response is zero
on any failure. Longer reads access each beat's container without coalescing.

HPROT and HMASTLOCK stay constant for the packet.

Use the largest naturally aligned power-of-two block at the lowest enabled
byte. Each block contains only enabled bytes within the AxSIZE container and
target word. Repeat for the remaining bytes. Zero strobes make no access.
A 32-bit beat with strobe `0x3` on a 64-bit target uses one 2-byte transfer
because the two enabled bytes form an aligned block.

From the first partial or zero-strobe word, an INCR write packet uses NONSEQ
SINGLE. After a SINGLE releases the bus, a pending read can use a gap where
a new INCR can hold the bus and delay the read.

Writes issue from the word buffer as data arrives. Targets that require a
declared burst length can set `undefined_length_bursts: false`. In this mode,
all writes use SINGLE. Each INCR read block uses the longest of 16, 8, 4 or 1
beats that fits the remaining bytes and boundaries.

An INCR or WRAP packet can retain the bus across blocks. A gap after a
completed block or SINGLE is IDLE. An open INCR write can stay BUSY across
a zero-strobe word while waiting for the next write transfer or packet end.

`hresp_width` defaults to 1. Use 2 for AMBA 2 targets. RETRY and SPLIT fail the
current packet.

For RETRY or SPLIT, the adapter records an abort at the first response edge,
while HREADY is low. In the second response cycle, it drives HTRANS to IDLE and
clears HSEL. The adapter holds HWDATA stable until the data phase ends.

For ERROR, the adapter preserves the next address and lets it complete in the
second response cycle. After RETRY or SPLIT, the adapter drains the packet's
remaining write fragments and returns one error response. It preserves read
responses already offered and returns zero data with errors for the remaining
words of that packet. Other packets keep their results. A cancelled address of
another packet restarts with NONSEQ.

Use two-cycle responses. An `ahb_lite` target has no HMASTER port. HSPLIT and
full RETRY/SPLIT arbitration are unsupported.

ERROR becomes SLVERR. Remaining burst transfers continue and side effects are
not rolled back. With the AMBA preset, an AHB-Lite target gets inverted
instruction in HPROT[0], privileged in bit 1, and modifiable and bufferable
in bits 3:2. See [target attributes](user-signals.md#target-attributes). The
shaping and HRESP fields
are rejected on non-AHB targets, including explicit defaults. Wide AHB targets
use the same merging and clamping rules as AXI, with at most 16 words and 1 KiB
per packet.

A FIXED beat wider than the target fails even with `fixed_bursts: single`.

## AHB5 basic properties

Set `protocol: ahb5` on either endpoint. AHB5 follows the transfer, burst,
wait, ordering and ERROR rules above. Targets need `attributes: amba` and
one-bit HRESP.

Exclusive and Shareable writes can wait for the target response. So can writes
with [HBUSER and a nonzero transport response width](ahb5.md#ahb5-user-signals).
These writes can report target errors even when bufferable. See [AHB5](ahb5.md)
for `ahb5` fields, HPROT, HNONSEC, HMASTER, exclusive transfers, user signals,
memory type mappings and IP-XACT details.
