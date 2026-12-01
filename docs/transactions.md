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
Pipelined Wishbone counts each accepted request until its response completes,
including the request held before network admission. See
[pipelined cycles](wishbone-pipelined.md#pipelined-cycles).

For the other initiators, a burst takes one capacity entry when its first
packet leaves and releases it when its final response packet returns. A burst
completed locally takes no capacity entry. Each single-beat piece of a
narrow-split burst uses its own entry. An [AXI5 atomic](axi5-atomic.md)
transaction holds one entry until both B and R (when returned) complete. A
data-returning atomic holds one write and one read tracker slot.
With [separate read and write paths](read-write-paths.md#capacity) the
two directions take entries by turns.

An ordering key is direction plus AxID, or just direction for AXI4-Lite. It can
have several bursts at one destination but drains them before changing
destination. Different IDs can answer in either order.

`id_table_entries` bounds the number of active ordering keys across reads and
writes. Its default is the smaller of initiator capacity and the number of
available keys. A new key waits while the table is full.

An entry frees when its last response reaches the initiator.

## Target capacity

[Full AXI](protocols.md) targets accept `max_outstanding` from 1 to 16.
Reads and writes share that packet capacity, and with
[separate read and write paths](read-write-paths.md#capacity) they take a last
free entry by turns. AXI4-Lite targets accept `max_outstanding` from 1 to
256 packets per direction. The 16-burst AXI cap fits a four-bit context table
index, and the 256-packet Lite cap fits an eight-bit FIFO index.

APB, AHB-Lite, AHB5 and classic Wishbone targets use `max_outstanding: 1`.
Pipelined Wishbone accepts 1 to 16 requests in flight. TileLink accepts 1 to 16
packet contexts. The default is 1. Targets do not inherit the transport setting.

Full AXI requests hold their entry until their final response leaves the
target adapter. Their writes can overlap across target IDs. Read overlap
follows target interleaving and width conversion constraints. An
`atomic: target` adapter holds one capacity entry until both B and R (when
returned) leave, while occupying one write and one read slot. AXI4-Lite changes
direction only after all earlier packets have answered.

Saved WRAP words do not reduce admission capacity. See
[WRAP conversion](width-conversion.md#width-transformation-details).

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
`max_outstanding` and `2^id_width` slots. A direction cannot hold more distinct
live IDs than its target capacity or its ID port encoding allows. This dynamic
remapping table follows open AXI ID remappers such as PULP `axi_id_remap`. Set
a nonzero `id_width`, `max_outstanding` above 1 and one flow. Exclusives,
timeouts and `atomic: target` are unsupported.

The first request of a key takes the lowest free ID. Further requests of that
key share the ID and complete in order. A new key waits when every ID is live.
The last B or RLAST for the key releases the ID as it leaves the response stage.
The target must return IDs it owns. The map records `slots_per_direction`.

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
can each hold another burst beyond that admitted capacity. The full AXI engine
can also collect two additional AW descriptors and one AR descriptor behind the
active request.

AWREADY and ARREADY depend on local state, without a combinational path from
network ready.

With shared paths, the full AXI request merger selects a direction before
waiting for an ordering key or destination change. A selected waiting request
blocks the other direction. A waiting write can also keep WREADY low.
AXI4-Lite selects eligible offers and excludes directions without free
capacity. In a burst spanning
several targets, its ID binds to its last beat's destination. A following burst
of that ID starts immediately only when it starts there.

Local completions count as a destination and obey same-ID ordering.

An explicit ID table has 1 through the smaller of capacity and available
direction-ID keys. A full AXI initiator with capacity one rejects
`id_table_entries`. A global ID table value that no multi-burst initiator uses
is rejected with `NCL_AXI4_ID_CAPACITY`. A Lite read/write table of one key
blocks switching direction until that key frees. Two keys remove that table
restriction.

More than 256 routing windows with any multi-burst initiator produces
`NCL_AXI4_CAPACITY_COMBINATION`.

A target capacity entry returns in the cycle after its final response leaves.
Target reads issue AR in arrival order and match the oldest pending read of RID.
Writes issue AW and W in arrival order. AW can precede completion of the
preceding write's W.

B completes the oldest write of BID. Different IDs can answer in either order.
With field or folded IDs, unmatched R returns SLVERR for that beat. Unmatched
B stays pending with BREADY low until it matches a pending write.

Refused directions occupy entries until their local responses leave. A local
write completes before later writes of its target ID. A local read waits for
earlier reads. AHB can admit another packet before the previous final response.
AXI4-Lite and pipelined Wishbone overlap packets in one direction at a time.

Splitting, conversion and crossings preserve per-ID order. A split burst does
not wait for unrelated earlier bursts, and later bursts follow once its requests
and W beats leave. The initiator's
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
