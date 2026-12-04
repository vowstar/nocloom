# Transactions

Related manuals: [Read response interleaving](read-responses.md),
[Packets](packets.md), [Progress and target timeouts](timeout-and-progress.md),
[Exclusive access](exclusive-access.md), [AXI5 atomic transactions](axi5-atomic.md).

## Initiator capacity

| Initiator | `max_outstanding` |
| --- | --- |
| [Full AXI](protocols.md), AXI4-Lite | 1 to 64, reads and writes combined |
| APB, AHB-Lite, AHB5, classic Wishbone | 1. Set it when `transport.max_outstanding` is above 1, or the definition fails with `NCL_AXI4_CAPACITY_COMBINATION` |
| Pipelined Wishbone | 1 to 64, includes the request held before network admission |

An initiator's `max_outstanding` overrides `transport.max_outstanding`.
[Pipelined Wishbone](wishbone-pipelined.md#pipelined-cycles) counts each
accepted request until completion, including one held before admission.

For the other initiators, a burst takes one capacity entry when its first
packet leaves and releases it when its final response packet returns. A burst
completed locally takes no capacity entry. Each single-beat piece of a
narrow-split burst uses its own entry. An [AXI5 atomic](axi5-atomic.md)
transaction holds one entry until both B and R (when returned) complete. A
data-returning atomic holds one write and one read tracker slot.

With [separate read and write paths](read-write-paths.md#capacity) the
directions alternate when both are eligible and request an entry. A lone
eligible
direction can take consecutive entries.

An ordering key is direction plus AxID, or just direction for AXI4-Lite. It can
have several bursts at one destination but drains them before changing
destination. Different IDs can answer in either order.

`id_table_entries` bounds the number of active ordering keys across reads and
writes. Its default is the smaller of initiator capacity and the number of
available keys. A new key waits while the table is full.

An entry frees when its last response reaches the initiator.

## Target capacity

AXI4 and AXI3 accept 1 to 16, 32, 64 or 128 entries. Read-write AXI4 and
AXI3 can set [separate pools](target-capacity.md#split-read-and-write-pools).
See [target limits](target-capacity.md#limits-by-protocol) for every protocol.

| Transfer | Capacity and order |
| --- | --- |
| Target default | Configured capacity 1, independent of transport capacity. Tagged classic Wishbone can queue another write packet. Back-to-back APB can queue a write and hold a response for the network |
| Full AXI | See [release timing](#capacity-and-ordering-boundaries), including silent timeout reclamation. Writes can overlap across IDs. Read overlap depends on interleaving and width conversion |
| Native atomic | Normally occupies one capacity entry until B and any required R leave. A data-returning operation uses a write slot and a read slot |
| AXI4-Lite | Serves one direction until its earlier packets finish |
| Saved WRAP words | Storage at the source or target does not reduce admission capacity. See [WRAP conversion](width-conversion.md#width-transformation-details) |

## Target identifiers

The ID port places the target flow in its lowest F bits. If the port holds all
three fields, the route class index and initiator AxID follow. The map lists
the layout in `definition.target_ids.ports.<target>` when any target ID port has
bits above its flow. Otherwise each port carries only the target flow.

| Field, low to high | Width | Content |
| --- | --- | --- |
| `flow` | F = `bit_width(flows - 1)` | Target flow of the mapping that holds the burst |
| `source_index` | P = `bit_width(c - 1)` for c reaching route classes, or zero for at most one | Index of the request's initiator route class |
| `axid` | W, the widest ID of the initiators that reach the target | Initiator AxID, zero-extended |

The index counts from 0. It takes the initiators that reach the target in byte
order of their names, and each initiator's route classes in declaration order.
A route class that does not reach the target has no index.

| Initiator | ID bits that count for W |
| --- | --- |
| Full AXI | `id_width` |
| TL-UL | `source_width` |
| TL-UH | `ceil(log2(max_outstanding))`, at least 1 |
| APB, AHB, AXI4-Lite, Wishbone | 0 |

| Map field in `ports.<target>` | Meaning |
| --- | --- |
| `width` | Width of the ID port |
| `fields` | Fields on the port with `lsb` and `width`. Zero-width fields are absent |
| `sources` | Initiator and `source_path` (route class index) of each index, in index order |
| `folded` | True when the port carries the folded form |

Target port widths come from `id_width` (up to 31 bits so `2^id_width` fits
32-bit unsigned counts) or the [default width](width-conversion.md#axi-targets).
A default width for several bursts holds all three fields when each connected
initiator has one route class. An `atomic: target` port without `id_width` also
gets a width holding all three fields.

A normal key consists of the target flow, initiator route class and source AxID.
Equal keys share a field ID and distinct keys have distinct field IDs.
AXI orders reads and writes separately, so a field ID has no direction bit.

Set `id_policy` on a full AXI target to choose the allocation rule.

| Policy | ID assignment |
| --- | --- |
| `automatic` | Default. Fields when F + P + W fits, [folded](#folded-target-identifiers) otherwise |
| `fields` | The three fields above, with zeros above them |
| `folded` | The flow and [folded word](#folded-target-identifiers), with at least one bit above the flow |
| `pooled` | One ID per active key in each direction |

On a pooled AXI4, AXI5 or ACE5-Lite target, each direction has the smaller of
its packet capacity and `2^id_width` slots. With `capacity_split`, use the
configured quota for that direction. Set a
nonzero `id_width`, `max_outstanding` above 1 and one flow. Exclusives,
timeouts and `atomic: target` are unsupported.

The first request of a key takes the lowest free ID. Further requests of that
key share the ID and complete in order. A new key waits when every ID is live.

Slot tables count owned RLAST and ordinary B transfers from the ID return stage.
Two-part writes need both parts. The last request of a key frees its ID.
Row tables count a selected native B or the expected final read beat on receipt.
The target must return IDs it owns.

The target ID port in the map and bundle reports `slots_per_direction` for a
shared pool or `read_slots` and `write_slots` for a split pool.

## Folded target identifiers

A folded port uses compact route-class and target-flow indices. Sources and
targets have separate index spaces, in endpoint name order then local index
order.

| Map field in `definition.target_ids` | Meaning |
| --- | --- |
| `source_paths`, `target_paths` | Global index of each initiator route class and target flow |
| `route_bits` | Width of each transaction field (`source_path`, `target_path`, `sequence`, `direction`) |
| `route_fields` | Transaction fields with `lsb` and `width` |

The transaction fields, from low to high, are `direction`, `sequence` (source
AxID), `source_path` and `target_path`. Zero-width fields are absent from
`route_fields`. The `sequence` field has the widest ID width across all
connected initiators in the network. `direction` is present when the network
has a connected initiator other than APB. It is 1 for a write and 0 for a
read. APB initiators contribute zero to both fields.

The map includes `route_bits` and `route_fields` if any port is folded or every
ID port carries just its flow.

The local target flow occupies the lowest `F` bits. Let `S` be the number of
bits above it. If `S` is zero, the flow is the entire ID.

Otherwise, split the transaction word into `S`-bit groups from its low end.
A last group with fewer than `S` bits adds only its own bits.
Each bit above the flow is the XOR of the bits at that position in all groups.
Changing just one group changes the ID.

See [ID guarantees](#target-id-guarantees) for ordering and exclusive accesses.

Error log records have their own initiator, target, ID and entry fields in
`definition.error_logs`. They are not target port AxID values. See
[error logging](error-logging.md).

## Capacity and ordering boundaries

At capacity one, reads and writes share one admitted burst. The next starts as
the previous final response reaches the initiator staging. A staged R or B can
wait at the external port while another burst is admitted. AW and AR port slots
can each hold another burst beyond that admitted capacity. Full AXI can also
hold descriptors behind the active request. The number
held before admission depends on the port pipes and engine profile.

AWREADY and ARREADY depend on local state, without a combinational path from
network ready.

With shared paths, the full AXI request merger selects a direction before
waiting for an ordering key or destination change. A selected waiting request
blocks the other direction. A waiting write can also keep WREADY low.
AXI4-Lite selects eligible offers and excludes directions without free
capacity. In a burst spanning
several targets, its ID binds to its last beat's destination. A following burst
of that ID starts immediately only when it starts there.

Local completions obey same-ID destination ordering. An explicit ID table has 1
through the smaller of capacity and available
direction-ID keys. A full AXI initiator with capacity one rejects
`id_table_entries`. A global ID table value that no multi-burst initiator uses
is rejected with `NCL_AXI4_ID_CAPACITY`. A Lite read/write table of one key
blocks switching direction until that key frees. Two keys remove that table
restriction.

Multi-burst sources reject over 256 routing windows
(`NCL_AXI4_CAPACITY_COMBINATION`).

Full AXI normally frees one entry on the final response, larger pools one cycle
later. Standalone read mergers use the network tail. A report timeout can
reclaim capacity silently. See [target timeouts](timeout-and-progress.md).

AR issues in order and R matches the oldest pending read of RID.
AW and W issue in order. AW can precede the previous write's last W.

B matches the oldest eligible write of BID. Two-part writes need both parts.
[Unexpected response IDs](read-responses.md#unexpected-target-response-ids)
follow the configured layout, ID policy and read mode.

Refused directions hold entries until their responses leave. Local writes keep
target ID order. See [local reads](target-capacity.md#local-read-completion).
AHB accepts the next packet after the previous packet's final response transfers
to the network. The AXI initiator can deliver B or the final R beat later.
AXI4-Lite and pipelined Wishbone overlap one direction at a time.

Splitting, conversion and crossings preserve per-ID order. Splitting adds no
drain of unrelated earlier bursts. Ordering, available
capacity and the request path still govern when the burst and later work issue.
The initiator's
[split-packet limit](packets.md#split-packet-limit) can delay the split burst
and the later bursts. A converted packet requiring several target bursts instead
waits for earlier responses and excludes later packets until its final response
returns.

## Target ID guarantees

| Target ID rule | Guarantee |
| --- | --- |
| Stable key | Initiator route class, AxID and target flow. A folded ID also depends on the direction |
| Flow | Lowest `bit_width(flows - 1)` bits |
| Target-monitor owner | Upper bits, first flag name in byte order at the top |

Requests sharing a target ID obey its AXI order, without read interleaving
within that ID. Field IDs depend on connected initiator names, route classes
and ID widths. Folded IDs depend on network endpoints, mappings, connectivity
and initiator ID widths. Different keys can share a folded ID.

Target flows share one engine and capacity. AXI without an ID port permits only
one target flow. APB selects only the active flow's PSEL and PENABLE while
broadcasting payload signals. AHB selects HSEL for the address flow and samples
responses from the flow of the accepted data phase.

With no data-phase flow selected, the ready value is high. The adapter
broadcasts it on `hready_<flow>` outside reset. Other outputs except HSEL
are also broadcast. See
[AHB target ready connections](ahb.md#target-ready-connections).

Lite selects AWVALID, WVALID and ARVALID by flow and drains
outstanding packets before switching flow. Repeated target port names end in
`_<flow>`. AXI uses one port set and returns the flow in BID and RID.

## Related topics

See [Target timeouts](timeout-and-progress.md#target-timeouts),
[Exclusive access](exclusive-access.md#exclusive-access),
[Shared request and response paths](timeout-and-progress.md#shared-request-and-response-paths),
[Bounded packets](packets.md#bounded-packets),
[Interleaved read data](read-responses.md#interleaved-read-data) and
[AXI5 atomic transactions](axi5-atomic.md).
