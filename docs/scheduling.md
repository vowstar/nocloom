# Scheduling

A scheduling level is a number from 0 to 7 that each request carries. Outputs
select the highest [inherited level](#inherited-level-rules), then apply their
[arbitration policy](arbitration.md). Reads and writes compete at switch
outputs.

A higher level cannot interrupt a [held grant](arbitration.md#arbitration).

An initiator takes its scheduling level from one source and can have one byte
budget.

| Level source | Field | Byte budget |
| --- | --- | --- |
| Fixed read and write levels | `qos.levels` | Optional `qos.shaper`. It holds new transfers while the initiator is above its budget |
| The AxQOS value of each burst | `qos.axqos_map` | Not supported |
| The byte budget | `qos.shaper` with `qos.marker` | The budget selects the level. It does not hold transfers |

## Fixed levels

An initiator sets `qos.levels.read` and `qos.levels.write`. Both default to
zero. Fixed levels do not read initiator AxQOS. A target with `axqos_levels`
drives AxQOS from the level of each request, see
[target AxQOS](axi5.md#target-axregion-and-axqos). FIFO
arbitration retains request arrival order before the level filter. Continuous
higher-level traffic can starve lower levels.

There is no global wait bound.

Nonzero levels support the following networks. All-zero fixed levels without
other scheduling options use the ordinary protocol capability checks.

| Sources | Targets | Scheduling options |
| --- | --- | --- |
| [Full AXI](protocols.md) | Full AXI | Fixed levels, AxQOS maps, shapers and markers |
| AHB-Lite and AHB5, also alongside full AXI | Full AXI | Fixed read and write levels from 0 to 7 |
| 32-bit APB | 32-bit APB | Fixed levels, shapers and markers |

Full AXI initiators and targets can be read-only or write-only. Requests in the
supported direction follow the same scheduling rules. A target refuses the
other direction as described in [Endpoint ports](protocols.md#endpoint-ports).

| Rejected combination | Diagnostic |
| --- | --- |
| Nonzero levels with AHB targets or in another mixed protocol network | `NCL_QOS_PROFILE` |
| Nonzero levels with `exclusive: network` or `target` on a target | `NCL_QOS_PROFILE` |
| Nonzero levels with a target timeout, with any `on_expiry` | `NCL_QOS_PROFILE` |
| Nonzero levels, a shaper or a marker with [separate read and write paths](read-write-paths.md) | `NCL_READ_WRITE_PATHS` |

AHB sources have no AWQOS or ARQOS ports and cannot set `qos.axqos_map`.
They cannot set `qos.shaper` or `qos.marker`. AHB5 HMASTER identifies a
manager and does not select a scheduling level.

## AxQOS maps

A full AXI initiator can set `qos.axqos_map`. Its 2, 4, 8 or 16 entries
select initiator AxQOS ports of 1, 2, 3 or 4 bits. Entry q is the level of a
burst whose AWQOS or ARQOS is q. Entries must be nondecreasing integers from 0
to 7. The initiator captures the level with the burst address.

The port indexes the table directly, so each additional bit doubles the
number of entries. Nondecreasing entries preserve the AMBA AXI4 AxQOS priority
ordering (IHI 0022E, section A8.1), where higher values mean higher priority.

A map cannot combine with fixed levels, a shaper or a marker on that
initiator. Initiators without a map have no AxQOS input ports. The generated map
file records scheduling configuration under
`definition.contract.arbitration.qos`. Its `ports` section lists physical ports.

## Bandwidth shapers

`qos.shaper` controls admission against an initiator byte budget.

| Field | Unit and range |
| --- | --- |
| `bytes_per_1024_cycles` | Bytes per 1024 initiator cycles, 0 to 65535 |
| `burst_bytes` | Burst budget in bytes, 0 to 65535 |
| `bytes_per_32768_cycles` | Bytes per 32768 initiator cycles, 0 to 2097151 |

A shaper charges 4 bytes for an APB transfer. For AXI it uses the address,
burst type, length and size of the initiator's request, including when the
network packs narrow beats into wider words. Write strobes do not change the
charge.

An AXI burst has AxLEN + 1 beats of up to 2^AxSIZE bytes. An unaligned INCR
burst excludes the byte positions before the start address from its first
beat. A FIXED burst repeats the start address, so it excludes those positions
from every beat. WRAP bursts start on a beat boundary.

In YAML, set exactly one rate field. A rate of R bytes per 1024 cycles equals 32
× R
bytes per 32768 cycles. The finer field reaches 2097151, or 32 × 65535 + 31.
Whole bytes per 1024 cycles use 10 fractional bits. Finer rates use 15.
Both forms use 17 whole bits for the burst budget plus one AXI burst.

A started transfer completes. A new transfer starts only while the initiator
owes less than `burst_bytes` + 1 bytes. Other transfers wait until the budget
recovers. The overshoot can include one transfer beyond the burst budget. Rate
zero stops admission after the budget is exceeded and never recovers.

A shaper supports a 32-bit APB3, APB4 or APB5 initiator, or a full AXI
initiator.
It can combine with fixed levels. The initiator's transport clock stays open
while it owes bytes.

Each AXI charge covers one whole burst packet under the
[accounting limits](#scheduling-profile-and-accounting). Connected targets
cannot set `read_side_effects: true`.

## Bandwidth markers

A `qos.marker` beside `qos.shaper` selects scheduling levels instead of
blocking admission. In this mode, `qos.shaper` acts as a byte meter and
`qos.marker` marks each request with its level. The four legal combinations are
fixed levels alone, fixed levels with a shaper, an AxQOS map alone, and a
shaper with a marker. An AxQOS map cannot combine with a shaper.

This split follows RFC 2475 section 2.3.3. A meter tracks rate and burst against
a profile (2.3.3.1). A marker sets priority from meter state (2.3.3.2), and a
shaper holds traffic to fit the profile (2.3.3.3). RFC 2697 gives an example
of single-rate marking.

The AXI meter charges each burst at its final response and reduces the byte
debt at the configured rate. The marker selects `under_level` at or below the threshold
and `over_level` above it. An AXI target with `axqos_levels` maps the packet's
level to AxQOS when it offers an AW or AR.

| Field | Contract |
| --- | --- |
| `under_level` | Level at or below the threshold, 0 to 7 |
| `over_level` | Level above the threshold, 0 to 7 |
| `threshold_percent` | Percentage of burst budget, 0 to 100 |

The transfer charge takes effect after its final response reaches the initiator.
A request retains its offered level until it enters the network. When the
initiator level rises, the network can upgrade the remaining work of its
transfers at the same target. The marker never blocks a request solely for
bandwidth.

A marker requires a shaper and cannot combine with fixed levels or an AxQOS
map. AXI initiators can use packet and issue pipes with a marker. APB
initiators cannot use those marker pipes.

## Scheduling profile and accounting

Fixed levels do not arbitrate the initiator's own read/write merge. That merge
chooses by burst before network scheduling. Capacity and ordering waits can
delay higher levels. Split-burst packet boundaries permit preemption.

AXI initiators of any supported width can carry levels. An AXI target must be at
least as wide as the network. A wider target keeps the request head's level when
it merges write beats or widens a read. If the target has `axqos_levels`, each
AW or AR uses that packet's level. Waiting work can increase inherited level
without changing the level on an offered AW or AR.

An all-APB scheduling graph requires 32-bit endpoints and no width adapters
or target timeout.

| AXI shaper or marker | Requirement |
| --- | --- |
| Maximum INCR burst | Fits every connected packet window, capped at 4 KiB |
| Every packet boundary | At least 4 KiB |
| Excluded conversions | Narrow splitting, WRAP decomposition, and a target narrower than the initiator. A wider target is accepted |

Marker thresholds compare whole bytes. The threshold is `burst_bytes` times
`threshold_percent` divided by 100, rounded down. The whole owed bytes of a
marker never exceed `burst_bytes`. The transport region stays awake while
bytes are owed or marker work is in flight.

After a request head enters, its required level can only rise until completion.
Budget recovery and blocked requests can upgrade it. Upgrades create no target
data access.

Data and upgrades alternate at packet boundaries, initially preferring data.
Stalls retain that choice. Submitted upgrades precede new request heads on their
path.

A persistent upgrade needs at most one selection per outstanding-capacity entry,
plus one already submitted transmission. A cycle bound requires bounded
downstream service and packet length.

## Inherited level rules

Inherited level is the highest level of represented work, including blocked
work. It propagates through the stages below when any configured level exceeds
zero.

| Place | Inherited level represented |
| --- | --- |
| Source entry | Packet head level. A marker also includes its present level and highest waiting transfer level |
| Switch output | Highest inherited level among inputs routed to that output, including unselected inputs |
| Pipe | Stored head level and upstream inherited level held back by its ready signal. A forward stage registers the latter |
| Narrowing adapter | Input inherited level |
| Widening adapter | Input inherited level and held output head level |
| Asynchronous FIFO | Synchronized input inherited level, every confirmed queued head level and the held output level |
| Related or edge-aligned crossing | Each fragment carries the higher of its incoming inherited level and its valid head level |
| Target response | In-use context levels and, one cycle later, inherited level of blocked requests or requests behind a stalled response |

A response captures its level when first offered and holds it until acceptance.
A request head leaving the arrival pipe occupies target capacity until its
response tail enters the response pipe. Reuse normally takes one cycle, except
immediately after another allocation.

In an asynchronous FIFO, every confirmed queued head contributes, including
heads behind lower-level fragments. Newly confirmed work can affect the next
receiving edge. Stalled
outputs retain their level after FIFO retirement. Inherited level can decrease
after high-level work leaves. An input that stays at a high inherited level has
no finite decay bound.

Map storage records list the clocks of shaper, marker and crossing resources,
including inherited level storage. The map uses `source/<name>/shaper` for
admission control and `source/<name>/marker` for budget based level selection.
The dependency graph has only the marker, as the nodes
`source/<name>/marker.control_valid` and `source/<name>/marker.data_held`.

## Request slots and paired replies

A marked source can use extra engine slots with a shared pool and a
packet or issue stage. This requires at least two outstanding requests.
Use the smallest of three counts for the extra slots. Count the packet
pipe slots, the remaining counter range and the unused slots below 64.

A two-slot packet pipe gives 6 engine slots for a limit of 4, 63 for 63
and 64 for 64. The request counter keeps its original width. The map
records `engine_slots` and `request_limit` by initiator under
`definition.marker_slots`. With a limit of 0, capacity controls admission.

Admission counts each request once. Completion counts its final accepted
response. An atomic write with read data holds its write slot until B and
the final R arrive in either order. The second response completes the write.
The marker applies the charge one cycle later. Stalls incur no charge.
