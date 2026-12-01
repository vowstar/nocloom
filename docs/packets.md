# Packets

## Bounded packets

Packet limits depend on both endpoints and the target window.
`transport.packet_limits` can narrow them for selected connected pairs. Each
entry needs a [full AXI](protocols.md) initiator and a connected target.

AHB initiators use target limits with native burst shapes. Wishbone and
TileLink use adapter limits. APB and AXI4-Lite issue one transfer at a time.

A packet limit entry has `source`, `target`, and at least one of `max_bytes` or
`boundary_bytes`. A pair can appear only once. Values must be powers of two and
at least the pair's alignment word (which fits a full endpoint beat). For each
limit the smaller of the configured value and the default applies.

`max_bytes` caps each packet's length. `boundary_bytes` keeps it within an
aligned address block. These are the two limits of an AXI burst, its length and
its 4 KiB boundary, which AXI packets also obey.

The table gives each target's baseline limits. Field names in the table refer
to that target.

| Target | Baseline packet bytes | Boundary |
| --- | --- | --- |
| Full AXI | `min(2^len_width * data_width / 8, 4096)` | At most 4 KiB and local address space |
| AHB | Smaller of 16 target words and 1 KiB | At most 1 KiB and local address space |
| APB, AXI4-Lite, Wishbone | 128 | Local address space |
| TL-UL, one context | 16 target words | At most 1 KiB and local address space |
| TL-UL, multiple contexts | One target data word | Local address space |
| TL-UH | `max_transfer_bytes` | Local address space |

The 4 KiB AXI boundary and 16-beat WRAP limit `{2, 4, 8, 16}` follow AMBA AXI
(IHI 0022E, section A3.4.1). The 1 KiB and 16-word AHB limits follow AMBA AHB
(IHI 0033A, section 3.5). The 128-byte baseline for APB, AXI4-Lite and Wishbone
holds the largest AXI exclusive access, 128 bytes (IHI 0022E, section A7.2.4),
in one packet. It also covers 64- and 128-byte cache lines.

On AXI5 and ACE5-Lite targets, [`max_transaction_bytes`](axi5.md#constraints)
can further reduce the packet byte limit and the boundary.
Window alignment can further reduce the boundary. The alignment word is the
larger endpoint word, with APB targets counting as 4 bytes. An initiator cannot
reach a window smaller than that alignment word.

For each pair, the effective default packet byte limit is the larger of the
target's baseline limit and the alignment word. Each TL-UL A message is one
beat and can transfer up to one target data word. A TL-UH target's
`max_transfer_bytes` still limits each TileLink message. For example, a 128-bit
AXI4 initiator with a 4-byte TL-UH target maximum has a 16-byte packet limit.
The target can split that packet into four 4-byte messages.

A packet keeps its selected target and route. A burst can cross mapping
boundaries and send later packets to another target. Before a packet changes
target, it waits for all earlier packets of that burst to complete. For the same
target, later packets need not wait for earlier responses when capacity and the
[split-packet limit](#split-packet-limit) permit. A write still returns one B,
and a read retains its original beat count and last beat.

The WRAP container is the aligned address block a burst wraps in (beat count
times beat size). WRAP packets follow the initiator and target WRAP limits. A
WRAP needing decomposition becomes INCR runs in wrap address order.

Narrow WRAP reads fold only when their container fits one physical target word
and one initiator word. Narrow WRAP writes fold when their container fits one
initiator word. Paths to [TL-UH targets](tilelink-uh-targets.md#tl-uh-targets)
and multi-context [TL-UL targets](tilelink-ul.md#targets) keep separate tail
and head runs.

An exclusive burst stays in one packet. A shape beyond its packet or window
boundary returns an error without target access. A tagged transaction to a
tag-capable target also stays in one packet ([AXI5 memory tagging](axi5-mte.md)).
An [AXI5 atomic transaction](axi5-atomic.md) also stays in one packet, and a
container that exceeds its pair packet or window limit returns SLVERR locally.

Narrow INCR transfers normally pack into the narrower endpoint word.
`narrow_bursts: merge_modifiable` sends each narrow non-modifiable INCR beat
separately when AxLOCK is clear. With `read_side_effects`, the aligned blocks
stay within that beat. Modifiable bursts can still pack into words. This option
changes non-modifiable transaction shapes beyond AXI A4.3 permissions. Use it
only with targets that accept those transformations.

## Packet length width

The network counts the beats of each packet in a length field. The generated
map JSON reports the field width as `definition.transport.len_bits`. NocLoom
derives it. It is not the `len_width` field of an endpoint. The width is the
smallest number of bits, at least 4, that can hold each of these counts minus
one.

| Count | Value |
| --- | --- |
| Initiator burst | The longest burst of each initiator, in initiator words |
| Pair packet | The longest packet of each connected pair, in words of the narrower endpoint |

| Initiator | Longest burst |
| --- | --- |
| Full AXI | `2^len_width` words |
| AHB, Wishbone, TL-UL | 16 words |
| TL-UH | `max_transfer_bytes` divided by the initiator word in bytes, at least 16 and at most 256 words |
| APB, AXI4-Lite | 1 word |

A pair's longest packet is the initiator's longest burst in bytes, capped by
the pair's packet byte limit (including `transport.packet_limits`). Except for
APB and AXI4-Lite initiators, a target with `exclusive` `network` or `target`
can raise the pair packet to at least `min(128 bytes, 16 initiator words,
initiator's longest burst)`.

## Miss packet limit

A named default cuts each miss into packets no larger than its miss packet
limit. Two word sizes set the limit.

| Word | Size |
| --- | --- |
| Target word | The default target's data width in bytes. APB targets count as 4 bytes |
| Alignment word | The larger of the target word and the initiator data width in bytes |

The limit is the smallest value in the next table, but not less than the
alignment word.

| Limit | Size |
| --- | --- |
| Packet length | `max(256, 2^L)` target words. 256 is the longest AXI4 burst (8-bit AxLEN, IHI 0022E, section A3.4.1). L is the [packet length width](#packet-length-width) |
| Boundary | The named default's [boundary](address-map.md#default-target-behavior) |
| Initiator burst | The initiator's [longest burst](#packet-length-width) in bytes. The cap is 4 KiB, or 1 KiB for an AHB initiator. The floor is one target word |

Miss packets also do not cross a block of that boundary, capped at 4 KiB and at
least the alignment word. A `transport.packet_limits` entry for the initiator
and its named default does not cap misses directly. Any `packet_limits` entry
can still lower L, and with it the packet length limit. A miss sent to the same
target as an automatic default uses the limits of that target's mapping instead,
so its packets can differ.

The table shows two networks. In each, a 64-bit AXI4 initiator with an 8-bit
`len_width` names `ram` as its default target. `ram` is a 32-bit AXI4 target
with one mapping from 0 to 64 KiB. The initiator's longest burst is 256 words of
8 bytes, 2048 bytes. In the first network, L is 8.

The second network adds `dma`, a 32-bit TL-UH target from 64 KiB to 128 KiB with
`max_transfer_bytes` 4096 and `size_width` 4. Its pair packet with the
initiator is 2048 bytes, the initiator's longest burst. That is 512 words of 4
bytes, so L is 9.

| Targets | L | Packet length | Boundary | Initiator burst | Miss packet limit |
| --- | --- | --- | --- | --- | --- |
| `ram` | 8 | 256 4-byte target words, 1024 bytes | 4096 bytes | 2048 bytes | 1024 bytes |
| `ram` and `dma` | 9 | 512 4-byte target words, 2048 bytes | 4096 bytes | 2048 bytes | 2048 bytes |

## Split-packet limit

Each initiator that sends bursts can have four counted packets in flight for
reads and four for writes. The count is fixed. `transport.packet_limits` and
`max_outstanding` do not change it.

A counted burst is a burst that the initiator splits into several packets,
folds, or packs from several beats. Its packets are counted packets. A packet is
in flight from the time its request leaves until its response completes. All
counted bursts of one initiator share the count, with any IDs and targets. A
burst that leaves unchanged as one packet is not counted. The packets that
`merge_modifiable` makes are not counted, although that option also splits
bursts.

When four counted packets are in flight, another counted packet in that
direction waits until one completes. An uncounted packet can proceed when the
initiator's request path is free.

Other initiators do not wait. The other direction of the same initiator waits in
one case. A burst that has sent a packet and waits before a later packet keeps
the initiator request path until its last packet leaves. Data, responses and
per-ID order do not change. If a target never answers a counted packet, the wait
does not end. A [target timeout](timeout-and-progress.md#target-timeouts) with
`on_expiry: error` answers that packet and ends the wait.

A separate limit counts bursts. For each direction, an initiator can have four
unfinished bursts that are counted or that `merge_modifiable` splits. A
fifth such burst waits until one completes.

## Packet shape rules

A packet ends at its alignment-word start plus the byte limit, or at the next
target-window boundary, whichever comes first. The boundary cannot exceed the
largest power of two dividing both window base and size. Packet overrides
require a connected full AXI initiator, valid values and at least one specified
limit. No option disables packet splitting.

| Limit | Value |
| --- | --- |
| Largest WRAP container | `min(16, 2^len_width)` initiator words, or 0 when `len_width` is 0 or absent |
| Initiator WRAP limit | `max(2 initiator words, min(64 bytes, largest WRAP container))`, or 0 when `len_width` is 0 or absent (64 bytes is a common cache line) |
| Target WRAP limit | Largest power of two up to the target's default packet limit, the largest reaching initiator WRAP limit and 16 full-AXI target words. Zero unless above one target word |
| Target ceiling | `min(4 KiB, 2^len_width * target word)` for full AXI targets. For other targets, the target's baseline packet bytes in the [bounded packets](#bounded-packets) table |
| Pair WRAP limit | Smaller of the target WRAP limit and the pair packet limit. Zero unless above one target word |
| Pair boundary | Window boundary, or a smaller `boundary_bytes` override |
| Window WRAP limit | `min(pair WRAP limit, initiator WRAP limit, pair boundary)`. Zero if either WRAP limit is zero |

A WRAP container larger than the window WRAP limit becomes INCR runs that obey
the packet limits. A pair `max_bytes` or `boundary_bytes` below both the
initiator's largest WRAP container and the target ceiling also requires
decomposition.

If any reached target requires WRAP decomposition, the initiator enables that
handling for all targets. A WRAP starting at its container base becomes INCR. An
oversized unaligned container becomes two INCR runs, then ordinary packets.
The target WRAP limit depends on every initiator that reaches the target. A new
or changed initiator can change how WRAP bursts of the others are decomposed.

A folded narrow WRAP writes by byte strobe. A folded read repeats its single
target word's data and result for the initiator beats it contains. Other reads
gather only the target words that contribute to each initiator beat. A failed
target word affects only the initiator beats that use it.

An AxLOCK WRAP always becomes INCR from its start. An exclusive burst
requiring a cut returns SLVERR without target access. FIXED and unmapped
sub-page tail portions remain single packets.

Narrow packing keeps the raw address, counts covered words and chooses full
packing-word size, or the smallest size covering one word's requested bytes. The
packing word is the smaller endpoint word. APB reads use the physical APB word.

Narrow AHB INCR reads pack only from an aligned packing-word address. Other AHB
INCR reads keep separate initiator beats. Zero strobes are retained in the
packed word. Returned words answer all initiator beats they contain, with data
outside requested bytes unspecified. When a packed INCR read word answers
several beats, its bytes beyond the burst end and below an unaligned start are
zero. See [width conversion](width-conversion.md#width-transformation-details).

## Read side effects

`read_side_effects` defaults to `false`. Set it to `true` on the target.
Use it for devices where extra reads change state, such as a FIFO data register.

The initiator then keeps eligible non-modifiable INCR accesses within their
requested byte range. It decomposes each request into naturally aligned
power-of-two blocks. This rule applies when AxCACHE's modifiable bit and AxLOCK
are clear. The first address selects the rule for the whole burst.

Eligible blocks are limited by the pair's byte limit and boundary. Only an
unaligned first beat can need blocks smaller than its beat size. Writes repeat
that first beat with block-specific strobes. Reads merge its block results
into one initiator beat.

Decode misses do not use exact blocks. An AHB target can read a narrower block
with that HSIZE. AXI shapers reject any connected target with read side effects.

For TL-UH and multi-context TL-UL targets, eligible WRAP tail and head runs
also use exact blocks.
FIXED, modifiable and exclusive bursts keep their packet rules, WRAP uses the
target's packet policy, and APB/AXI4-Lite initiators remain single aligned
transfers. Targets with whole-word read granularity still read the whole word.
