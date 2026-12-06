# Link parity

Link parity adds odd parity to the packet fragments on every link of the
request and response graphs. It detects bit errors in the links, their pipes,
their width adapters' inputs and their clock crossings. It is off by default.

## Configuration

```yaml
transport:
  link_parity: {header: true, payload: true}
clock_domains:
  - {name: main, clock_port: clk, reset_port: reset_n, test_port: test,
     parity_error_port: parity_error}
```

| Field | Default | Effect |
| --- | --- | --- |
| `transport.link_parity.header` | `false` | Protect the header of each fragment |
| `transport.link_parity.payload` | `false` | Protect the payload of each fragment |
| `clock_domains[].parity_error_port` | None | Output port of the domain's parity error |

With either part protected, every domain that holds an endpoint or a switch
must name `parity_error_port`. Other domains must not name it. Without link
parity, no domain can name it. A violation gives `NCL_LINK_PARITY`. The port
name follows the rules of the other port names.

In C++, set `TransportOptions::link_parity` and
`ClockDomain::parity_error_port`.

## Protected bits

A link carries fragments of a transport word. A fragment is one transfer on a
network channel, see [arbitration](arbitration.md). A fragment has a header and
a payload. Valid, ready and the inherited level sideband have no parity.

| Part | Bits | Parity group | Parity bits |
| --- | --- | --- | --- |
| Header | Every control field of the fragment, such as address, IDs, route fields, burst fields, count, error, first and last | The whole header | 1 |
| Answer count | The data bits that hold the beat count of a decode miss answer, see below | Those bits of every 4-byte lane | 1 on response links when the header is protected, none with `compact_failure_responses` |
| Payload | Data, byte enables and data user bits | One group per 4-byte lane: the lane's 32 data bits, its 4 byte enables and its data user bits | Word bytes / 4 |

For each 16-byte memory tagging granule, the tag and its update bit
join the payload group of the first 4-byte lane of the granule.
Header-only parity does not protect these bits.

Each parity bit makes the number of ones in its group and the parity bit odd. A
checker reports a fragment when a group that it checks holds an odd number of
flipped bits, the parity bit included. So any single flipped bit in a checked
group is detected. Two flipped bits that fall in the same groups cancel and are
not detected.

The narrowest link word has 4 bytes. Every link word is a whole number of
4-byte lanes, up to 32 lanes at 128 bytes. A 64-byte word carries 16 payload
parity bits (592 data, byte-enable and parity bits without data user bits). A
128-byte word carries 32 payload parity bits (1184 bits without data user
bits). With odd parity, a group that is all zero together with its parity bit
fails the check. A link word that is stuck at zero, parity bits included, fails
the header group and every payload data lane that are protected.

A read that misses the address map can be answered by one response fragment.
Its data holds the beat count of the answer in the low bits of each 4-byte
lane. The answer count group covers those bits. The checker uses this group
only on such an answer, so a flipped count bit is a header error there. On
other fragments these bits are data, and only their payload lane protects
them. Without header parity the count has payload parity only, like the data.

The map lists the bit layout as `network.link_parity`, see
[map fields](map-fields.md#link-parity).

## Generate and check points

A link runs from the sending switch or endpoint to the receiving one. Its
stages are the sender pipe, the width adapters, the clock crossing and the
receiver pipe. See [pipes](pipes.md) and [network](network.md#route-and-word-behavior).

| Point | Action |
| --- | --- |
| Link start | Generate parity |
| Pipe, including `half`, `bypass_port` and `ungated` pipes | Carry the parity bits in the slots |
| Clock crossing | Carry the parity bits in the crossing slots |
| Width adapter input | Check the fragment |
| Width adapter output | Generate parity for the new word |
| Link end | Check the fragment |

A part of a link from one generate point to the next check point is a parity
segment. Each check point is one checker. The map names each checker
`parity/<link>/<segment>`, with segments numbered from 0 at the link start.

The logic inside a width adapter, a switch or an endpoint has no parity. A
segment protects the slots and wires between its two points.

## Checker behavior

| Error | Action |
| --- | --- |
| Header | The checker reports the error and blocks its segment. The fragment does not reach the next stage. From the next cycle until reset, the checker passes no fragment on and takes no fragment from the link |
| Payload | The checker reports the error. The fragment goes on unchanged |
| Header and payload in one fragment | The header action. One report |

A header error can corrupt a route, a destination or a packet boundary, so
the network does not use that fragment. Packets that wait behind a blocked
segment stay there until reset. Recovery needs a reset of the whole
network.

A checker reports each error once. It reports a header error when the fragment
is offered and a payload error when the next stage takes the fragment. A
fragment that waits under backpressure gives one report.

An [error log](#error-log) can record the checker and
the failed groups. A payload parity report leaves the response code unchanged.

## Error output

Each checker holds its report in a register for one cycle. Each domain with
checkers has one register behind its `parity_error_port`. A held report of any
checker in the domain sets it, so the port goes high two cycles after the
report. It stays set until the domain's reset. The port is an output of the
generated module, clocked by its domain.

Reset clears the block and error registers. The parity bits in pipe and
crossing slots follow the payload reset of
[`reset_coverage`](clocks-and-resets.md). A checker ignores a slot without
valid.

## Error log

Set `watch_parity: true` on a log to collect failures from every
[link parity checker](#generate-and-check-points). Link parity
must be enabled. For this log, omit `watch`, `whole_record`,
`target_address_bits`, `accept.flags` and a `serial_word_bits` other than 32. A
violation gives `NCL_LINK_PARITY`. Set `accept.classes` to `[parity]` or omit
it to log parity errors, or set `[]` to reject them. Parity records always
include their class.

Parity logs allow link pipes and link clock crossings. The register window uses
32-bit APB4 and needs a 32-bit network without scheduling levels. A log receives
records from a checker in another domain through an asynchronous FIFO. Each
checker domain holds one record until the log or FIFO takes it.

A window can serve parity logs and target logs. The
[target log restrictions](error-logging.md#supported-networks) apply
when the window serves a target log.

When several checkers in one domain report at once, the lowest checker index
wins and the other reports are dropped. While a checker domain still holds a
record, it drops later reports. The loss travels with the held or newly selected
record and sets `record_overflow` when the chain takes it. The logger alternates
between ready domains, so arrival order can differ from detection order.

A full logger with `wait_when_full` clear keeps its record, drops a new
accepted record and sets `record_overflow`. A clear of `record_held` in the
same cycle makes room for the arriving record, even with `wait_when_full`
set. A new overflow takes priority over a clear of `record_overflow`.
A network reset discards waiting records and clears the banks.

## Parity record layout

In a bank with `capability_link_parity` set, the access fields in `STATE`
and the transaction record words read zero except for the fields below.
These fields come from the checker and use no bits of the fragment header.

| Offset | Bits | Field | Meaning |
| --- | --- | --- | --- |
| `0x08` | 31:0 | `record_parity_checker` | Zero-based index in the map's `network.link_parity.checkers`. The entry names the link, segment and clock domain |
| `0x0c` | 0 | `record_parity_payload` | 1 for payload, 0 for header |
| `0x0c` | 1 | `record_parity_response` | 1 for a response link, 0 for a request link |
| `0x10` | 31:0 | `record_parity_groups` | Bit 0 is set for a header error. For payload, bit `n` reports the 4-byte lane `n` |

The group mask can have several bits set. The map gives the implemented
widths and the C header defines the field positions.

## Synthesis

A segment without a register on every path has its generator and its checker on
the same nets. Examples are a direct link, a link with only a `backward` pipe
and a link with a bypassed pipe. In such a segment the fragment and its parity
bits pass parity keep buffers (`_nocloom_parity_keep` instances) at the
generator. Keep every instance of `_nocloom_parity_keep` through synthesis, for
example with a dont_touch attribute. If synthesis removes them, it can merge the
generator and checker logic and remove the check. The map marks these segments
with `launch_kept`.

## Cost

| Item | Cost |
| --- | --- |
| Link wires and slots | Each slot and crossing slot holds 1 header bit and word bytes / 4 payload bits. With header parity, a response link also holds 1 answer count bit |
| Each checker | 2 registers (block and report), an exclusive-OR tree per group |
| Each domain | 1 error register |
| Header check depth | About log2 of the header width, then one AND on the fragment valid |
| `_nocloom_parity_keep` | Parity keep buffers on the fragment and parity bits of each segment without a register on every path |
