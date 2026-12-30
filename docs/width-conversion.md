# Widths and AXI target interfaces

## AXI targets

AXI4 targets accept ID widths from 0 to 31. Without `id_width`, a single-packet
target defaults to 4 unless it uses `exclusive: target` or `atomic: target`.
Otherwise, NocLoom
derives the width from initiator IDs and initiator count, with enough bits for
target flows and exclusive owners. Read each AXI target's ID width from
`definition.endpoint_transactions.targets.<target>.id_width` in the map. AXI4
target length widths are 4 to 8 bits, default 4.

AXI3 targets require a length width of 4. Target capacity is in
[target capacity](target-capacity.md). Initiator capacity and read interleaving
are in [transactions](transactions.md) and [read responses](read-responses.md).

AXI targets preserve supported FIXED, INCR and WRAP accesses within packet and
conversion limits. A packet can become a separate target burst. The initiator
still receives its original response shape.

## Width conversion

APB initiators place their physical word in a 32-bit container.

A wider initiator splits into target words. A narrower transfer can merge into a
target word. Write strobes preserve the selected bytes, and unstrobed bytes
reach the target as zero. Read words gather into each initiator beat as soon as
that beat is complete. A failed subresponse makes that entire initiator beat
zero.

Conversion accumulates errors in the source response. The target protocol
sets the drain rules, including
[AHB RETRY and SPLIT](ahb.md#ahb-target-transfers).

A FIXED beat wider than the target engine is refused. APB engines use a 32-bit
container even at 8-bit and 16-bit ports. INCR and WRAP
pieces retain their byte address sequence under the packet rules. A wide
physical port does not permit an AxSIZE transfer wider than 128 bytes. Read
values outside the requested byte lanes are unspecified, except as stated for
[packed INCR reads](#width-transformation-details).

See [axi4_endpoint_widths.yaml](../examples/axi4_endpoint_widths.yaml) and
[bounded packets](packets.md#bounded-packets).

Request adapters and response narrowing adapters change word width by a factor
of two per stage. Converting requests or narrowing responses between 128 bytes
and 4 bytes uses a chain of five 2:1 stages (128, 64, 32, 16, 8 and 4 bytes).
Response widening uses one response assembler per widening link, up to a 32:1
ratio from 4 bytes to 128 bytes in a single stage.

## Width transformation details

The default `narrow_bursts: merge` packs narrow beats into words regardless of
AxCACHE. A wider AXI target can merge them again. Packing reduces the number
of transfers. It can change the address, size, length or burst type beyond the
rules for non-modifiable transactions in AMBA AXI and ACE IHI 0022E, section A4.3.
Use this profile only with targets that accept those transformations. Without
a target merger, the target receives the INCR descriptor from the initiator's
packetizer.

`narrow_bursts: merge_modifiable` sends each beat of an eligible mapped
non-modifiable narrow INCR as a separate packet. When such a burst starts at
an unmapped address, including a page hole, it uses one source pool unit and
does not pack data: unmapped runs stay miss packets and any mapped tail beats
leave singly at the source AxSIZE. It also changes the transaction shape. See
[bounded packets](packets.md#bounded-packets) for the scope of this option.

A merged INCR keeps its start address and counts covered target words. Several
words use full target size. A single word uses the smallest size covering its
bytes, including an unaligned full-width initiator beat. A narrow WRAP fitting
one word becomes one INCR at the container base with the container size.
Replayed packed INCR read words contain zero in bytes beyond the source burst's
end. These words also keep bytes below an unaligned start at zero.

When the converter packs a multi-word WRAP, the target receives full-width
transfers. A packed unaligned write sends the completed start word last.
Full-width WRAP and FIXED pass
unchanged when no other conversion rule applies.

Downsizing keeps the first piece's raw start address. Later pieces start at
their first target word. An unaligned first beat sends no word below its start
word. WRAP containers of 2, 4, 8 or 16 target words stay WRAP. Larger containers
become two INCR runs in wrap order.

Each run respects packet length limits. A burst wider than its target never
converts FIXED into pieces. Decode precedes width refusal. Unmapped FIXED
returns a decode error.

Conversion pipelines up to four pieces per direction. Local completions wait for
prior converted responses. Responses retain one accumulated B and the original
RLAST, including 64-bit Lite to 32-bit targets.

Width conversion creates no additional outstanding entry.

The following rules apply to multi-word, nonexclusive AXI4 WRAP reads.
Source packing requires equal endpoint widths, ordinary memory and an uncut
burst. A WRAP contained in one target word can fold to a single read.
AXI3 does not use saved-word replay at the initiator.

| Target layout and route | Target read | Return of the start word's low lanes |
| --- | --- | --- |
| Slot table with target replay | Full-word WRAP | The target saves low lanes for replay. Eligible wide merges use [shared stores](#wrap-start-words). The outlet holds target RREADY low during replay |
| Row table with source replay | Full-word WRAP | The initiator saves low lanes for each active read and emits them after the final target word |
| Row table without source replay or a width merger | Native narrow WRAP | The target supplies the beats in source order |
| Row table with a width merger | Packs an aligned multi-word WRAP. An unaligned multi-word WRAP keeps its shape | Packed reads use the [shared read buffer](target-capacity.md#storage) |

In per-endpoint width mode, a slot-table target keeps its merger when a
request or response route contains a width adapter. It also keeps the merger
when a reaching source has more than four engine slots. A dispatch pipe
prevents source packing.

Source replay needs a read-capable AXI4 engine on a row-table target with
no merger, dispatch pipe, error log observer or read side effects. Read
interleaving blocks larger than one target word prevent source replay.
Exclusive access, atomic operations or memory tags anywhere in the network
prevent source replay.

Every reaching initiator must use an AXI4 engine at the target word width.
AXI3, AHB, Wishbone and TileLink initiators, clamped initiators and initiators
that split narrow bursts are excluded. The target and all reaching initiators
must also have no translation or byte-group metadata.

The initiator engine normally has `max_outstanding` slots. For a pooled
initiator with a scheduling marker, the count includes packet-pipe slots up
to the counter limit. The slot count times the source width in bits must be
at most 256. With no merger or source replay, an uncut narrow multi-word
WRAP read keeps its native shape at the row-table target.

A saved word at the source needs no second transfer from the target. With
one source slot, the packetizer holds the final incoming word until the last
source beat transfers. With multiple slots it can accept that word earlier.
Without a target width merger, multi-word WRAP writes to a row-table target
keep their narrow shape. For capacity limits, see [Target capacity](target-capacity.md#limits-by-protocol).

## Beat rates

See [interface timing](interface-timing.md) for cycle and ready-path guarantees.

Request headers share links with W, and R shares links with B. Packet
boundaries, capacity and competing traffic reduce the
[interface rates](interface-timing.md). See
[half-rate pipes](pipes.md#pipe-operation).

## Wide transport words

The default network word is at most 32 bytes. Set the network or switch word
to select a wider size. A link can derive a wide word from its end switches.

Direct attachments to a 64-byte or 128-byte node accept only AXI4 and AXI3.
Other protocols connect through a 32-byte or narrower node and a link. AXI5 and
ACE5-Lite routes cannot cross a 64-byte or 128-byte node or link. Any network
with a 64-byte or 128-byte word rejects scheduling levels
(`NCL_TRANSPORT_WORD_COMBINATION`).

Wider words serve 512-bit and 1024-bit full-beat bursts. A narrow beat uses only
the byte lanes selected by its address and size.

Each plane is a 4 by 4 mesh with one source and one target at each position.
At 1 GHz, the traffic matrix offers each of 16 source groups 64 GB/s per
direction in 512-byte bursts. The total offered load is 2.048 TB/s. Two flows
share each busiest link. The four-plane case splits each group across four
physical ports. Count bytes transferred in a timed run to get throughput.

| Mesh and port width | Source ports | Demand/port | Capacity/port | Link capacity/group | Peak load | Switches | Adapters | Storage entries |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 32-byte mesh, 1024 bits | 16 | 64 | 128 | 32 | 4.0 | 64 | 224 | 625 |
| 128-byte mesh, 1024 bits | 16 | 64 | 128 | 128 | 1.0 | 64 | 0 | 401 |
| Four 32-byte meshes, 256 bits | 64 | 16 | 32 | 128 | 1.0 | 256 | 0 | 1601 |

Rates are GB/s per direction. Peak load is demand divided by capacity on the
busiest link. Switch counts include both directions of the read and write
graphs. Storage entries come from `network.storage` in the map.

## WRAP start words

A narrow WRAP read can span several target words and start inside a word.
The target returns the starting word first. Its lower lanes supply the final
beats.
The target merge can keep the lower seven eighths of that word for replay.

Shared stores require a separate AXI4 target merge with interleaved reads.
Every reaching initiator must use AXI4. These ports, the target and the network
word must all be 64 bytes wide or all 128 bytes wide. No link adapts widths.

The target needs 2 to 16 slots without `capacity_split`. At least one reaching
initiator needs more than four request slots. The network must have exclusive
access disabled. The target has no read side effects or dispatch pipe and
interleaves at single-word granularity. Reaching initiators use unclamped
widths and the default narrow-burst packing.

To check a configuration, generate its map without `wrap_start_words`.
The key is available when the target's `network.wrap_start_words` entry gives
a positive `stores` count. Row-table targets and targets without the merge
have no entry.

| Item | Rule |
| --- | --- |
| Key | Target `wrap_start_words` (C++ `Target::wrap_start_words`), 1 to the target's `max_outstanding` |
| Default | Subtract `floor(max_outstanding / 4)` from `max_outstanding`. This gives 6 stores for 8 reads, 3 for 4 and 2 for 2 |
| Taking a store | An unaligned multi-word WRAP read takes the lowest free store on entry. Its last beat releases the store |
| Full stores | A read that needs a store waits at the merge until a store is free. Other reads need no store |
| `max_outstanding` stores | No read waits for a store |
| Zero stores | No reaching initiator can send a read that needs replay. Only addresses that decode to this target within the initiator's address range count. A write-only source, a source with `len_width` 0 or 1, or a path that cuts every WRAP larger than one target word needs no store |

The map lists each eligible merge under `network.wrap_start_words`, including
merges with zero stores. Each entry gives the store count, the read capacity
and the rule for waiting for a store. Setting the key on a target with zero
stores or without an eligible merge reports `NCL_TARGET_WRAP_START_WORDS`.
The same diagnostic applies to counts outside the range.

Two eight-read targets with 512-bit and 1024-bit ports ran mixed full-rate
traffic. With six stores, every read started and finished by its cycle in the
32-byte configuration. With five or fewer stores, some reads waited.
Another stimulus kept eight unaligned multi-word WRAP reads at one target.
Individual reads were delayed by up to about 110 cycles with six stores and
about 300 cycles with one store.

## Wide logic counts

The table below gives mapped cell counts from Yosys 0.67 (`2d1509d1b`) with
`yosys -p 'read_verilog *.v; synth -auto-top -flatten; stat'`, excluding
`$scopeinfo` cells. The three rows use the `half_pipe`, 4-input `switch_output`
and depth-4 `wide_crossing` test fixtures at 32, 64 and 128 bytes.

| Structure (Yosys 0.67) | 32 bytes | 64 bytes | 128 bytes |
| --- | --- | --- | --- |
| Half-rate link pipe (with data user) | 1.00x (335 cells) | 1.96x (655) | 3.87x (1295) |
| 4-input switch output (round-robin) | 1.00x (5911 cells) | 1.97x (11671) | 3.92x (23191) |
| Async FIFO (depth 4, 296/592/1184 bits) | 1.00x (3613 cells) | 1.98x (7166) | 3.95x (14270) |
