# Read response interleaving

## Interleaved read data

Set these options to describe when an AXI4, AXI5 or ACE5-Lite target changes
read response IDs.

| Value | Target promise |
| --- | --- |
| `read_interleaving_disabled: true` | Complete each read before another ID's read data |
| `read_interleaving_disabled: false` | IDs can alternate after every word |
| `read_block_words: 2`, `4` or `8` | Keep that many target words together before changing ID |

A read starting inside a block is split at the block boundary. The default is
one target word when the interface can interleave. Otherwise each read runs to
completion. The network preserves read response order within each initiator ID.
Different IDs can complete out of order.

Explicit read interleaving options have these requirements.

| Scope | Requirement |
| --- | --- |
| Network | One clock domain, no `topology` or `transport` configuration |
| Endpoints | One or two initiators and one or two targets, each with 32 or 64 data bits. The supported protocols are AXI4, AXI5 and ACE5-Lite |
| Endpoint fields | Each initiator and each target that sets an interleaving option needs `len_width: 8` and the usual ID and capacity limits |
| Targets | The same protocol, data width and access mode. All omit `max_outstanding`, or all set it to the same value |
| Targets with an interleaving option | One flow and one mapping. No exclusives, atomics, timeouts, pipes, user fields or read side effects |
| Initiators | Each can use a different supported protocol. Data widths must match. All omit `max_outstanding`, or all set it to the same value. Every initiator must reach each target that sets an interleaving option |
| Initiator exclusions | No access, narrow-burst, ID-table, default-target, translation-target, user, scheduling, route-class or pipe configuration |
| Block size | `read_block_words` is 1, 2, 4 or 8, up to 32 bytes. With `read_interleaving_disabled: true`, it can only be 1 |
| Larger blocks | A block larger than one target word must contain a whole initiator word |
| Access | A read-only target without an ID port allows only `read_interleaving_disabled: true`. Write-only targets reject both fields |

## Read response segments

[Full AXI](protocols.md) targets can interleave IDs by default when their
configuration can keep distinct read IDs in flight. Wider initiators gather each
pending read separately. Reads sharing a target ID cannot interleave. See
[saved WRAP words](width-conversion.md#width-transformation-details).

On a shared response path, a waiting B can precede a new R packet or a
change of read. On separate paths, B uses its own response storage.

A response word leaves when the next word is shown, it is the packet tail, or
one cycle after no successor was found. An R gap can therefore delay a word by
one cycle. A segment ends before a different read or after two cycles without
a next word. On shared paths a segment can also end before a B. Every switch
releases its grant at that segment end. The next segment competes again.

The initiator ends a read only on its packet-final word, not on a segment
boundary.

With `read_interleaving_disabled: true`, a shared response join holds each read
through completion. With a larger block, words inside the block do not wait for
successors. On shared paths B waits for the block boundary. An unaligned read
splits at the first block boundary. A WRAP larger than the block splits if its
start lies inside one.

RID matching still applies. The network does not check whether the target honors
this promise.

## Unexpected target response IDs

These rules apply to full AXI targets with multiple outstanding entries and
an ID port. The map and bundle list the rules by target under
`definition.contract.target_outstanding.unexpected_response_id`. The entry
records the layout, ID policy and behavior of each available response channel.
Port rules describe the outlet with its built-in response stages. Additional
endpoint pipes can accept responses before they reach the outlet.

These matching rules apply before a [target timeout](timeout-and-progress.md#target-timeouts).
After expiry, late responses can drain without completing a request.

B matches the oldest eligible write of its target ID. Different IDs can answer
in either order. A [Match write](axi5-mte.md#combined-write-response) or
[persistent CMO](ace5-lite-opcodes.md#persistent-cache-maintenance) can need
two parts. It completes once both arrive. An unmatched BID produces no error
response for a request.

With field or folded IDs, a slot table can take B into a free parking stage.
The stage holds it until a write matches. A write-only target can first
take B into its built-in B pipe. The slot table behind that pipe waits for
a matching write and room.

A pooled slot table can accept B or R into its return stage when there is
room. A response there cannot advance into the slot table while its physical
ID has no owner. The table matches an owned response using its logical ID key.

For these generated targets, each R beat selects the oldest eligible read
with its RID. The target can alternate IDs at the configured block boundary
when interleaving is enabled. With `read_interleaving_disabled: true`, the
target promises complete bursts. A change to another eligible RID selects
that read. The adapter does not check this promise.

With room and an eligible read, a slot table can accept a mismatched beat.
Its oldest eligible read receives SLVERR for that beat.

A row table can take B when its parking path has room. With field or folded
IDs, an unmatched B can park until a write matches. With pooled IDs, an
outlet handshake discards a B or R whose physical ID has no owner.
In normal operation, row-table RREADY needs an outstanding target read and
room in the response path. With an owned pooled ID, an accepted R with
no eligible match is discarded. With field or folded IDs, the oldest eligible
read can receive SLVERR for an accepted mismatched beat.
