# Address map

Each target declares one or more global address windows, or belongs to a
[striped region](address-stripes.md). A mapping contains `base`, `size`,
optional `local_address`, optional `when` and optional `flow`. `local_address`
and `flow` default to 0.

## Target mappings

The window includes addresses greater than or equal to `base` and less than
`base + size`. For an address decoded by this map, the target byte address is
`local_address + source_address - base`. The local interval must fit the
target's address width.

| Window kind | Rules |
| --- | --- |
| Whole pages | Base and local address are 4 KiB aligned. Size is a multiple of 4 KiB |
| Sub-page | Size is a power of two from 4 through 2048 bytes. Base and local address align to size. AXI5, ACE5-Lite, AXI4, AXI3, AXI4-Lite, AHB, Wishbone and TileLink mappings must contain at least one target data word. A TL-UH mapping also aligns base, size and local address to [`max_transfer_bytes`](tilelink-uh-targets.md#tl-uh-targets) |
| Conditional | Whole pages only |
| Alias | Another mapping can reach overlapping local target addresses |

Each mapping must fit the global address space without addition overflow.
There is no separate mapping count limit. YAML input still has the
[size and node limits](definition.md#input-rules).

Initiator `address_width` limits global addresses. Target `address_width` limits
local addresses. Each target flow that connectivity admits for an initiator must
have a mapping or striped region base below that initiator's limit. Address
tables clip windows to that limit. A routing window is the part of one mapping
that one initiator decodes to its target.

An address in a sub-page tail hole returns an error without accessing a
neighboring window.

Top-level `address_stripes` declares [striped regions](address-stripes.md)
instead of per-target mappings. A striped region spreads one global address
range across several target flows in equal stripes. Each member target sees one
compact local interval with no holes.

Within one 4 KiB page, each [route class](network.md#endpoint-flows) of an
initiator that reaches any sub-page routing window must reach all such windows
of the initiator. That class need not reach windows of the initiator's
[default target](#decode-misses). This rule applies to [full AXI](protocols.md)
initiators with `max_outstanding` above 1.

An access from a route class to a sub-page window that the class does not reach
returns an error and does not access the target.

## Address selectors

`address_inputs` declares input ports with `name`, `width` and `clock_domain`.
Each width is 1 to 32 bits. The declared domain samples the input. Every
initiator whose decode uses that input must be in that domain.

`address_selectors` declares named conditions with `name` and `equals`. `equals`
maps input names to unsigned values that fit their widths. At least one input
comparison is required. Unlisted inputs do not affect that selector.
The network supports 32 selectors because the decoder uses one bit per
selector in a 32-bit mask.

A mapping's `when` maps selector names to Boolean results. Every named selector
must have that result for the mapping to decode. Omit `when` to accept any
selection. Each input serves a selector and each selector serves a mapping.

The decoder orders predicates by input position, starting with the last input
declaration, then by comparison value. Equal predicates use selector declaration
order, which can change the widths of mapped target addresses.
IP-XACT output writes each supported mapping condition as a remap state.

With more than 16 selectors in the network, the map reports whether each
initiator can have an unmapped address under some selector assignment.
If the search reaches its planning budget, it records a possible hole. The
budget is at most 65536 search states, as many as 16 selectors have assignments.
See [map fields](map-fields.md) for how to read the result.

Keep address inputs stable during affected traffic. See
[selection timing](#address-selection-timing). See
[mode_remap.yaml](../examples/mode_remap.yaml).

## Decode misses

A decode miss makes no target bus access. For a legal atomic access, a whole
unmapped page completes at the source, even with a named default target. See
[atomic decode rules](axi5-atomic.md#supported-classes-and-local-answers). For
ordinary misses, set `default_target` to use a connected target's response path.
See the [miss packet limit](packets.md#miss-packet-limit). That target takes the
role of the default subordinate that AMBA AXI recommends for an access that does
not decode (IHI 0022, Read and write response structure).

Local completion of an ordinary miss requires one outstanding transaction per
direction and no `default_target`. All reachable routing windows must start and
end on 4 KiB boundaries, because legal AXI bursts stay within one page. Address
selectors, target-response logs, multiple outstanding bursts, TL-UH or
`qos.shaper` require a target response path. Parity-only logging does not.

With `qos.shaper`, the shaper charges the miss at request admission. When
`qos.marker` is set, the bandwidth marker charges it at completion.

Without `default_target`, a routed miss uses the
[four-step order](#default-target-behavior) across connected targets. It checks
[aligned blocks](#overlap-and-packet-boundaries) and address tables use the same
rule. Validation fails with `NCL_CONNECTIVITY_REFERENCE` if no unshadowed window
is reachable. Access attributes and burst boundaries do not affect this choice.

Local misses use no network links and complete independently of target state.
With `on_expiry: report`, TL-UH and multi-context TL-UL targets can still
answer later misses. Other expired targets discard them. See
[target timeouts](timeout-and-progress.md#target-timeouts).

## Error responses

Each full AXI or AXI4-Lite initiator uses the responses below by default.
With `slverr_only: true`, decode, target and translation failures return
SLVERR. An eligible WriteDeferrable retains DEFER and UNSUPPORTED. OKAY and
EXOKAY keep their protocol meanings. A failed exclusive write that completes
with OKAY still returns OKAY.

| Failure | Default AXI response |
| --- | --- |
| Ordinary address or connectivity miss, including a gap in a decoded page | DECERR |
| AXI3 locked request (`AxLOCK = 10`) with other fields valid | DECERR on a start address miss, SLVERR on a hit. The ingress completes both without target access |
| AXI3 reserved request (`AxLOCK = 11`) | SLVERR at the ingress without target access |
| Legal AXI5 atomic to a wholly unmapped page | DECERR on B and any required R |
| Legal AXI5 atomic to an unmapped part of a decoded page | SLVERR on B and any required R |
| Target SLVERR, APB PSLVERR, AHB ERROR | SLVERR |
| Refused ordinary transfer or mapped failure with `on_expiry: error` | SLVERR. An [exclusive write](exclusive-access.md#exclusive-writes-after-timeout) without a match in the network monitor or the reader table returns OKAY |
| Target DECERR on a read | DECERR on each initiator beat supplied by that target read |
| Target DECERR on a write | DECERR write response |
| Untranslated request to a target window without `axi5.untranslated` | DECERR with no target access. See [AXI5 untranslated transactions](axi5-untranslated.md#target-selection) |
| Target TRANSFAULT on an untranslated PRI request | TRANSFAULT on `v2` through `v4` AXI5 or ACE5-Lite initiators, or SLVERR with `slverr_only` |
| Target TRANSFAULT on a non-PRI or physical request | SLVERR |
| AXI4-Lite write with several target words | Response code of the first failed word |

A failed read beat returns zero data. If any target word of a merged initiator
beat fails, that whole initiator beat returns zero.

Each initiator read beat merges only the target sub-reads that supply its bytes.
Any DECERR returns DECERR. All OKAY returns OKAY, and all TRANSFAULT returns
TRANSFAULT. Any SLVERR, or mixed TRANSFAULT and OKAY, returns SLVERR. See
[response codes for untranslated transactions](axi5-untranslated.md#response-codes)
for the multi-beat read rule.

An exclusive beat returns EXOKAY only when every contributing sub-read reports
exclusive success. A target EXOKAY on a non-exclusive read is a protocol error
and returns SLVERR. A failed target word affects only the initiator beats that
use it.

APB initiators report every failure as PSLVERR. AHB initiators report supported
failures as the two-cycle ERROR response. See [protocols](protocols.md) for
bufferable AHB writes. Wishbone uses ERR and TileLink uses denied or corrupt.

Internal responses distinguish decode and target failures by default, even when
every AXI initiator reports SLVERR. Compact responses require `slverr_only: true`
on every AXI initiator and no class capture in any target-response log. Parity
logs can still record their class.

In networks with AXI initiators that all report failures as SLVERR, the
compact format tends to use fewer logic cells. Set
`transport.compact_failure_responses: true` to choose the compact format.

## Overlap and packet boundaries

The decoder splits mappings into aligned power-of-two blocks. Smaller
overlapping blocks decode first. Equal overlapping blocks are rejected with
`NCL_ADDRESS_OVERLAP`. A containing target cannot hide an unreachable smaller
target when another initiator reaches both. The remainder of an AXI or AHB
mapping must contain whole target words.

INCR packets in a 4 KiB page that holds sub-page mappings cut at every reached
mapping edge. A containing mapping also cuts at directly contained mapping
bases, except its own base or another mapping's end. A WRAP container crossing
an edge becomes INCR pieces. Other WRAP containers stay whole unless other
packet limits require cuts. Before changing target, a packet waits for earlier
packets of its burst to answer.

Earlier mapped writes stay committed if later packets miss. Reads return mapped
data followed by error beats. Other bursts can continue during that wait.

Global addresses are zero-extended from the initiator width. Local target
translation preserves high address bits through the supported 48-bit range.
Mappings can end exactly at the address-space limit.

## Default-target behavior

An explicit `default_target` must name a connected target with a reachable
unshadowed routing window, or validation fails with
`NCL_CONNECTIVITY_REFERENCE`. A miss routed there uses its selected routing
window without a bus access. Reads return the requested number of zero-data
beats, and writes consume all W beats before returning B.

Both named and automatic routed misses choose a target flow in four steps:

| Step | Candidate set | Tie order |
| --- | --- | --- |
| 1 | Reachable ordinary mappings with an unshadowed routing window below the initiator address limit | Smallest mapping size (live aligned block for automatic), global base, target name (automatic), condition |
| 2 | Reachable striped region members below the initiator address limit | Smallest `stripe_bytes`, first-stripe base, target name (automatic) |
| 3 | Reachable ordinary mappings with an unshadowed routing window across the full address width | Same as step 1 |
| 4 | Reachable striped region members across the full address width | Same as step 2 |

Conditions sort by selector name, `false` before `true`, shorter prefix first.
A winning stripe uses its first stripe window. A winning ordinary mapping uses
the first routing window on that flow in condition then internal base order.
With target-response error logging, a source reaching one target flow keeps its
full address. Other automatic misses steer to the winning aligned block, and
named defaults steer to the smallest aligned block of the miss window (below
the initiator limit first, then across the full width).

Malformed burst shapes return SLVERR before decode. Width-conversion refusal
follows decode, so an unmapped request still returns a decode error.

An automatic default cuts misses by the selected mapping's limits. A named
default derives miss cuts from the whole address space. Its boundary is the
smaller of the protocol boundary and the natural alignment of unconditional
reached mapping bases. Zero bases and bases at another mapping's end do not
narrow it, because no unmapped address lies directly below them. Conditional
mappings do not narrow it.

The protocol boundary is 4 KiB for AXI, 1 KiB for AHB, or the local address
space if smaller. APB and AXI4-Lite use the local address space.

A default target accepts a miss only while empty and blocks other packets until
that miss response leaves. APB, AHB, AXI4-Lite and AXI write misses wait at
least one arrival cycle. An AXI target of capacity one accepts a miss regardless
of the direction's turn. An AXI write miss answers in the following cycle unless
an older write of its ID or occupied response storage delays it.

Misses add no completion slot. They inherit the default target's failed state
and `on_expiry` setting.

## Address selection timing

Address inputs default to one bit. Conditions that cannot hold are rejected.
Windows with mutually exclusive conditions can overlap. Other overlapping
windows require the same condition and obey the nested-block rules.

Each distinct mapping condition takes a plane number above the global address.
The global address width plus the bits for plane numbers must fit in 48 bits.

The target is selected when the first request enters the packet path, with the
read request or first W beat. A burst waiting for capacity, its first W beat or
the other direction follows changing address inputs until that decision. After
selection, all its packets keep the decision, and traffic already in the network
completes at its selected target. Keep inputs stable around sampling edges. The
inputs have no synchronizers.

## Read error timing

An initiator read beat becomes available after the response words holding its
target sub-reads arrive and output capacity permits it. A widening response link
can gather several target words into one of those words. A first target DECERR
does not delay that beat until the target burst ends. A local miss makes no
target access and returns the requested number of zero-data beats. See
[error selection](#error-responses). Failed words do not cancel later accesses
or undo completed effects.
