# Link loads

The link load report takes a traffic matrix and a definition. It gives the
transfers per second at every position of every link, the capacity there and
their ratio. It also gives the load of declared cuts and the entries that
initiators, targets and cache stages need.

The report states demand and capacity limits. It gives no queueing delay,
stability, fairness or sustained throughput guarantee.

Related manuals: [Path report](path-report.md), [Packets](packets.md),
[Target capacity](target-capacity.md), [CLI](cli.md).

## Request the report

| Interface | Request |
| --- | --- |
| CLI | `loads <definition> --traffic <file> --out-dir <dir>` |
| CLI check | `validate <definition> --traffic <file>` |
| C++ | `link_loads(plan, matrix)`, then `link_loads_json` or `link_loads_csv` |

`loads` writes `nocloom_<name>.link_loads.json` and
`nocloom_<name>.link_loads.csv` into a new directory. `--format json` or
`--format csv` writes one of them. `--contributor-limit` sets the flows listed
for each position and the inputs for each switch output. The default is 8. Set
it to 0 to list all entries.

Both commands print the network peak and, when available, the ranked link
and position with their own bounds. A valid matrix exits with code 0 even
above a load of 1. The report changes no RTL file.

## Traffic file

The file is YAML with the extension `.yaml` or `.yml`.

```yaml
traffic_version: 1
flows:
  - name: cpu_reads
    initiator: cpu
    direction: read
    rate: 100 M/s
    bytes: 64
    alignment: 64
    addresses:
      - {base: 0x0, size: 0x1000}
targets:
  - {name: mem, occupancy_ns: 20, responses: contiguous}
clocks:
  - {clock_domain: main, period_ps: 1000}
```

| Field | Values | Default |
| --- | --- | --- |
| `rate` | A decimal number without a sign and a unit. Transactions: `/s`, `k/s`, `M/s`, `G/s`. Bytes: `B/s`, `kB/s`, `MB/s`, `GB/s`, `TB/s`. Prefixes are decimal. Bit rates and rates without units are rejected | Required |
| `bytes` | Bytes of one transaction, 1 to 4096, in whole beats of the initiator. At most 2^`len_width` beats. AXI5 also limits bytes to the initiator's `axi5.max_transaction_bytes`. With `axi5.regular_only: true`, use 1, 2, 4, 8 or 16 beats | Required |
| `alignment` | Alignment of the start address in bytes. A power of two from the beat size to 4096 | Required |
| `address_space` | `physical` or `virtual` | `virtual` for AXI5 untranslated v1/v2. `physical` otherwise |
| `addresses` | Ranges with `base`, `size` and an optional `weight` from 1 to 4294967296. Base and size are multiples of the alignment. Every range fits the initiator's `address_width`. Physical ranges also fit the network's `address_width` | Required |
| `ids` | Inclusive `first` and `last`, with `first` at most `last`. IDs fit `id_width` and are used equally | Every ID of the initiator |
| `route_class` | A route class of the initiator. If the flow also gives `ids`, they must all take this class | The classes of the IDs |
| `burst`, `beat_bytes`, `exclusive` | Only `incr`, the initiator data width and `false` are supported | Those values |
| `targets[].occupancy_ns` | Time from the admission of a packet to its last response leaving the target adapter | Unknown |
| `targets[].responses` | `contiguous`: each read packet answers with consecutive full words of one response code. `gaps`: any other answer | `gaps` |
| `clocks[]` | A domain period in ps. A fixed domain override derives the common root period from its ratio. Otherwise the planned root period applies. Qualified domains respect the root and ancestor bounds in [clock planning](clocks-and-resets.md#domains) | The planned period, else unknown |

Whole numbers accept decimal or `0x` hexadecimal and `_` between digits.
`traffic_version` and `route_class` accept decimal only. The occupancy times
and `read_hit` accept decimals or fractions such as `7/2`.

The start addresses of a range are all multiples of the alignment whose burst
stays in the range and within one 4 KiB page. For AXI5, the burst also stays
within one block of `axi5.max_transaction_bytes`. With
`axi5.regular_only: true`, each start also aligns to the transaction size.
Each legal start gets an equal share of the range's weight. A range with no
legal start is rejected. See IHI 0022 Issue L A3.1.3 and A3.1.8 and
[AXI5 constraints](axi5.md#constraints).

## Supported traffic

| Part | Supported |
| --- | --- |
| Initiator | AXI4, AXI3 and AXI5 without a shaper |
| Target | AXI4, AXI3 and AXI5 without `read_side_effects` |
| Burst | INCR with beats of the initiator data width from an aligned start |
| Paths | Shared, separate and mixed read and write paths |
| Network | No scheduling marker. No mapping with a `when` condition for flows that use the address map |
| [AXI5 untranslated](axi5-untranslated.md), v1/v2 | Virtual only. Without `translation_target`, the address map selects connected MMU targets |
| AXI5 untranslated, v3/v4 | Physical uses the address map. Use a separate flow with `address_space: virtual` for requests with AxMMUVALID high |
| Virtual with `translation_target` | The planned packet limits and target flow 0 cover the full initiator address space |

Any other traffic fails with `NCL_TRAFFIC_UNSUPPORTED`. An address that
decodes to no connected target fails with `NCL_TRAFFIC_ADDRESS`.

## Transfers

A transfer is one fragment handshake at a link position. A position has a
word of W bytes, as the [path report](path-report.md) lists it. A packet is
one part of a burst after [packet limits](packets.md#bounded-packets). It has
D bytes and starts at byte offset `o` of a word.

| Packet at a position of W bytes | Transfers |
| --- | --- |
| Read request | 1 |
| Write request | `ceil((o mod W + D) / W)` |
| Write response | 1 |
| Read response, `contiguous` | `ceil((o mod W + D) / W)` |
| Read response, `gaps`, W above the target word T | From the `contiguous` count to `ceil((o mod T + D) / T)` |
| Read response from a target wider than the initiator | One for each initiator beat, and S / W for each beat where W is below the beat size S |
| Write request from an initiator narrower than a target that does not merge narrow writes | The same as the row above |

For a narrower initiator, the model packs writes for words of up to four bytes
or a planned [width merger](width-conversion.md#width-transformation-details).
This includes a fused row-table merger.

Useful bytes are D for a write request and a read response, and 0 for the
other packets. Wasted bytes are transfers times W minus useful bytes.

The table shows 64 bytes from two start offsets.

| Word W | Offset 0 | Offset 8 |
| --- | --- | --- |
| 8 | 8 | 8 |
| 16 | 4 | 5 |
| 32 | 2 | 3 |

## Capacity

| Place | Transfers per second |
| --- | --- |
| Position in a clock domain | 1 / period |
| Position with a `half` pipe | 1 / (2 * period) |
| Position with a `half` pipe and a bypass port | From 1 / (2 * period) with the pipe active to 1 / period with bypass active |
| Asynchronous or `related` crossing | At most one transfer per cycle of the slower side. The rate depends on when credits return. The lower capacity bound is unknown |
| `edge_aligned` crossing | The slower side |

Load is transfers divided by capacity. The lower load bound uses the upper
capacity bound. The upper load bound uses the lower capacity bound.

A link takes the largest lower and upper load bounds of its positions and
crossing. The network peak takes those bounds over all links. An unknown
upper bound leaves the maximum's upper bound unknown.

The report ranks links with a known lower bound by upper bound, then by
lower bound. An unknown upper bound ranks first. Positions use the same
order. Ties keep the first link in plan order or position in data flow order.

## Exact, bounded and unknown values

| Status | Meaning | JSON fields |
| --- | --- | --- |
| `exact` | One value | `value`, `decimal` |
| `bounded` | A lower and an upper bound. A bound that is not known is `null` | `low`, `high`, `low_decimal`, `high_decimal`, `reason` |
| `unknown` | No value. It is never 0 and never infinite | `value` is `null`, `reason` |

`value`, `low` and `high` are exact fractions such as `17/20`. The decimal
fields have 9 significant digits. A numerator or denominator beyond 128 bits
fails with `NCL_TRAFFIC_RANGE`.

## Cuts

A cut names a set of switches of one graph.

```yaml
cuts:
  - {name: left, graph: request, nodes: [a]}
```

| Field | Content |
| --- | --- |
| `carries` | `both`. When a link that leaves the set carries only reads or only writes, the cut has a `reads` row and a `writes` row |
| `links` | The links from a switch of the set to a switch outside it that carry the traffic of the row |
| `demand` | Transfers of the packets that enter the graph in the set and leave it outside, at the widest word of `links`. No route needs fewer |
| `useful_bytes` | Useful data bytes of the same packets |
| `capacity` | The sum of each link's capacity limits. Each link takes its smallest capacity bound over its positions and crossing |
| `load` | `demand` divided by `capacity`. A lower bound above 1 proves that every routing over the cut overloads at least one of its links |
| `routed` | The transfers that the routes put on `links`, each at its widest word |
| No leaving link | `word_bytes` and capacity are 0. The load is unknown |

## Occupancy

Each number is a rate times a time from Little's law.

| Row | Rate | Time | Compared with |
| --- | --- | --- | --- |
| `initiators[]` | Bursts | Pipe cycles of the request route, `occupancy_ns` of the target, pipe cycles of the response route | `limit`, the `max_outstanding` of the initiator |
| `targets[]` | Packets | `occupancy_ns` | `limit`, the total `max_outstanding` of the target (even with `capacity_split`) |
| `caches[]` | Fills | `miss_occupancy_ns` | Nothing. NocLoom has no miss table |

For nonzero traffic, `entries` of an initiator is a lower bound when known.
It leaves out waiting, clock
crossings, endpoint stages and pipes with a bypass port. A burst that reaches
two targets counts the longer time.

`byte_limit` is the byte rate at which `entries` reaches `limit`. It is an
upper bound at an initiator and follows
the declared occupancy time at a target. Zero or unknown entries give an
unknown byte limit. `response_storage` of a target is unknown, because
a matrix states no time for which an initiator holds a response. A rate of
zero uses no entries, even when its occupancy time is unknown.

## Cache stages

A cache stage describes a cache between a front target and a back initiator
of one [external component](external-components.md). Each front target can
appear once. Several stages can name the same back initiator.

```yaml
caches:
  - {name: llc, front: llc_in, back: llc_out, read_hit: 3/4, fill_bytes: 64,
     write: through, miss_occupancy_ns: 150}
```

| Result | Value |
| --- | --- |
| `front_reads` | Read transactions per second at the front target port, one per packet after splitting |
| `fills` | `front_reads` times `1 - read_hit`. The hit fraction uses the front port transactions |
| `read_bytes` | `fills` times `fill_bytes` |
| `write_bytes` | With `write: through`, the front write bytes |

`cache_backs` sums the demands of all stages at each back initiator. Listed
flows must match the read total and any exact write total. A mismatch gives
`NCL_TRAFFIC_CACHE`. Link loads count only the flows listed in the matrix.

When only some stages give a write rule, the report gives a lower bound.
Listed writes must carry at least that rate. Without any write rule, the
write rate is unknown. `listed` is false when the back has no declared flow.

## Report fields

See [CLI, JSON and CSV fields](link-load-report-fields.md).

## Examples

Pair each definition below with its `.traffic.yaml` file, such as
[single.traffic.yaml](../examples/link_loads/single.traffic.yaml).

| Example | Traffic | Peak load |
| --- | --- | --- |
| [single](../examples/link_loads/single.yaml) | 100 M/s reads and 50 M/s writes of 64 bytes on 8-byte words at 1 GHz | 0.85 on the response links: 800 M read and 50 M write transfers |
| [shared](../examples/link_loads/shared.yaml) | Two initiators with 600 M request transfers each into one link | 1.2 on the shared link |
| [clocks](../examples/link_loads/clocks.yaml) | 400 M response transfers from a 625 MHz domain to a 1 GHz domain | At least 0.64 at the crossing |
| [half](../examples/link_loads/half.yaml) | 400 M request transfers through a `half` pipe | 0.8 at the pipe, 0.4 before it |
| [wide](../examples/link_loads/wide.yaml) | Unaligned 64-byte bursts on 8, 16 and 32-byte words | 0.85. Read data with gaps is bounded on the wider words |

In a 3 by 3 [mesh](library.md#mesh-topology-helper), `i00` writes to `t02`
and `i20` writes to `t01` at 1.6 G request transfers each. X before Y gives
a peak of 1.6. Y before X shares a link and gives 3.2. The cut around
column 0 has demand 3.2 G transfers and a load above 1 with either order.
