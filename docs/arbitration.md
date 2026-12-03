# Arbitration

An output chooses the highest
[inherited level](scheduling.md#inherited-level-rules) before applying
its policy among equal candidates.

| Unit | Meaning |
| --- | --- |
| Fragment | One transfer on a network channel |
| Packet | One or more fragments |
| Segment | A consecutive part of an interleaved response packet |

A request packet keeps its output until the receiver accepts its final fragment.
An interleaved response releases its output at segment boundaries. Stalls and
gaps within a segment do not release the output.

| Policy | Equal-level selection |
| --- | --- |
| `round_robin` | Rotate after service |
| `fifo` | Oldest request arrival. Simultaneous arrivals keep their previous relative order, highest candidate first after reset |
| `rotating_priority` | Rotate priority among candidates |
| `level_round_robin` | Keep a separate round-robin position per level |
| `fixed_priority` | Use the declared candidate order |

| Policy | State per output with `n` candidates | Use |
| --- | --- | --- |
| `round_robin` | One position of `ceil(log2(n))` bits | Equal turns with one position |
| `fifo` | One order bit per pair of candidates | Serve the oldest request |
| `rotating_priority` | One counter of `ceil(log2(n))` bits | Advance after each completed packet or response segment, regardless of the winner |
| `level_round_robin` | One position per scheduling level | Keep each level's turn |
| `fixed_priority` | No policy state | Give a chosen requester first priority |

These sizes follow the fixed priority, variable priority and matrix arbiters in
Dally and Towles, Principles and Practices of Interconnection Networks,
sections 18.3 to 18.5. One bit per candidate pair is `n(n-1)/2` bits.

Common arbiter types include round robin, first come first served, static
priority and two-level priority with fair service within each level.

A node can override its individual outputs with another explicit policy.

The top-level `arbitration` object has an optional `policy`. The default is `round_robin`.
A node's `arbitration` field is a list of output overrides. Each entry requires
`output` and `policy`.

`fixed_priority` is valid only in this list. Its `priority` list must contain
every candidate once, highest first. An output is named `node/name` or
`endpoint/name`. Candidate names use `node/name` for predecessors and
`endpoint/name` for entries.

## Arbitration order and bounds

Candidates sort by endpoint or predecessor node name in byte order. A node sorts
before an endpoint with the same name. With shared paths, reads and writes share
the output arbiter state. With
[separate read and write paths](read-write-paths.md), each copy of an output
has its own arbiter with the same policy. A single-candidate output has no
arbiter and rejects an override. Unknown outputs, repeated overrides and
incomplete or duplicate priority entries are rejected.

Only fixed priority accepts `priority`.

The table counts competing packet or response segment grants that finish
while a request remains valid and the consumer continues accepting transfers.
On a link that carries levels, these bounds apply while the request stays at
the highest eligible level. A lower level has no overall wait bound.
For `level_round_robin`, the request must also stay at one effective level.

| Policy | Competing grants completed while one of `n` candidates waits |
| --- | --- |
| `round_robin`, `fifo` | At most `n - 1` |
| `rotating_priority` | At most `2^ceil(log2(n))` |
| `level_round_robin` | At most `n - 1` other grants at the same level |
| `fixed_priority` | No bound. Higher-priority candidates must eventually yield |

FIFO simultaneous arrivals keep their previous order, highest candidate first
after reset. A served candidate goes last. A withdrawn request loses its place.
Round robin starts at candidate 0 after reset and searches after the last
released candidate. Its cursor advances only when the packet or segment tail
transfers. Level round robin starts each level at candidate 0 and searches
after the last candidate served at that level.

Serving one level does not move another level's turn.

Rotating priority is an oblivious arbiter (Dally and Towles, *Principles and
Practices of Interconnection Networks*, 2004, section 18.4.1). For power-of-two
candidate counts, its priority order matches the PULP `common_cells`
`rr_arb_tree` with `FairArb` set to 0. It advances a wrapping
`ceil(log2(n))`-bit counter from zero at each packet or response segment tail transfer.
Its binary priority tree splits `n` candidates into a lower
`floor(n/2)` half and an upper half. At each node, the highest remaining counter
bit selects which half goes first, and lower bits order both halves.

Each split gives both halves equal shares of a period of `2^ceil(log2(n))`
completed grants. Each grant serves one packet or response segment. Assume all
candidates request continuously at the same highest eligible level and the
receiver keeps accepting transfers. With a power-of-two count, each candidate
receives an equal number of grants. The number of bytes depends on the grant's
length.

Each candidate takes first place at least once per period. It waits for
at most `2^ceil(log2(n)) - 1` other grants, or `2^ceil(log2(n))` including
a grant already held.

The map records effective policies, candidate order, override origin, fixed
priority order and service bounds. A grant counts at the level that received
it. Interleaved response segments compete again after releasing their grants.

With shared paths, each initiator merges its reads and writes before the
network. With separate read and write paths there is no merger. The two
directions take turns only for a
[capacity entry](transactions.md#initiator-capacity).

The full AXI request merger prefers reads after reset. Reads have no source
data to wait for. Selecting a write first can delay a simultaneous read by tens
of cycles while the write waits for W data. After a burst ends, the other
direction gets priority.

A selected direction keeps its grant through capacity and ordering waits.
A started burst holds the path until the next stage accepts its final packet.
This keeps its packets together while the two directions share state for
capacity, burst pieces and target order.

An AXI4-Lite transfer has one beat at the initiator. The merger checks shared
capacity before selection and holds the grant until the receiver accepts the
transfer's final packet. The directions can compete again after each
single-beat transfer. A write competes with its data ready, so serving it first
in a reset tie lets the buffered write data leave sooner.
Each release flips the preferred direction.

A full AXI read or write that stays eligible waits for at most one competing
burst. With AXI4-Lite, either direction waits for at most two competing
transfers while it stays eligible. These bounds count accepted final packets,
including any competing grant already held. The receiver must eventually
accept each grant. Data, capacity, ordering and backpressure can extend the
wait in cycles.
