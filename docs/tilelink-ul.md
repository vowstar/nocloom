# TileLink TL-UL

See [TileLink](tilelink.md) for endpoint fields and shared options.

## Initiators

A TL-UL external master sends A requests and accepts D responses. The initiator
captures each request before it enters the network. A request that has not
handshaken can be withdrawn or changed, as section 4.1 permits.

`a_source` maps to the network transaction ID and returns as `d_source`.
Different sources can complete in any order. The external master must use a
source only once until its D response is accepted, including that clock edge.
Requests with different sources can remain in flight together. These rules
follow sections 6.4 and 6.5.

Network read and write responses share D. Each accepted response gives
priority to the other direction. A waiting write response can be preceded by
at most one read response. A lone response uses the next free D slot.
D backpressure can extend the wait.

| Request field | Behavior |
| --- | --- |
| Get size and address | Select the read bytes. Get ignores its mask |
| Put mask | Selects write bytes within the active lanes. Sparse masks are supported |
| Data lanes | Little-endian byte order |
| Get and Put A param | Reserved bits are ignored |
| Attributes sent to other protocols | PROT `010`, CACHE `0000`, LOCK zero, no user or QoS information |

TL-UL includes only Get and Put operations. An external master that sends any
other opcode, including Intent, violates the TL-UL port protocol. The port
returns denied without target access for every such opcode and param value.
Sizes above 2 and writes marked `a_corrupt` are also denied without access.

A rejected message is consumed before its response. The response size and
source copy the request, and param is zero.

| Rejected request | Response |
| --- | --- |
| Get, ArithmeticData or LogicalData | Denied AccessAckData with zero data and corrupt set on every beat |
| PutFullData or PutPartialData | Denied AccessAck |
| Intent, for param 0 through 7 | Denied HintAck |
| Opcode 6 or 7 | One denied AccessAck. This is not a TL-C completion |

## Targets

The target sends A requests and accepts D responses. It keeps at most one
TileLink message in flight, with source zero. It reuses source only after the
response handshake. Increasing `source_width` does not increase capacity.
The external slave must support Get, PutFullData and PutPartialData for sizes
0 through 2 at every mapped address.

A network packet becomes naturally aligned single-beat messages.

| Packet content | Target behavior |
| --- | --- |
| Read byte interval | Split into aligned blocks |
| Full target word write | One PutFullData |
| Partial word write | Can use several smaller PutPartialData messages, in increasing byte order |
| Zero-strobe write | No target access |
| AXI packet with several TileLink writes | Write response combines their results |
| FIXED burst | Rejected without access unless `fixed_bursts: single` is set |

Packet formation can merge narrow AXI reads into a larger interval. To retain
the original byte range of non-modifiable reads, set `read_side_effects: true`.
See [read side effects](packets.md#read-side-effects).

`a_param` and `a_corrupt` are zero. Get data is zero. Unselected write data
bytes are zero. Protection, cache, QoS and user information have no TileLink
ports.
The port accepts a response in the same cycle as its A handshake. D ready
depends on local response storage, with no combinational dependency on A ready.

## Mapping to other endpoints

From a TL-UL initiator to another protocol's target:

| TileLink request or result | AXI4 | APB | AHB-Lite |
| --- | --- | --- | --- |
| Get | One beat with AxSIZE equal to A size | A physical-word read | One or more aligned reads |
| PutFullData, PutPartialData | One W beat with WSTRB from A mask | PSTRB on APB4. APB3 and APB2 reject partial physical words | Writes shaped to active bytes |
| Source | Network transaction ID. Target IDs are assigned separately | No bus ID | No bus ID |
| Target read error | RRESP error gives corrupt AccessAckData | PSLVERR gives corrupt AccessAckData | ERROR gives corrupt AccessAckData |
| Target write error | BRESP error gives denied AccessAck | PSLVERR gives denied AccessAck | ERROR gives denied AccessAck |

Requests supply PROT `010`, CACHE `0000` and LOCK zero to the target attribute
mapping. With `attributes: amba`, these become the corresponding AXI, APB and
AHB outputs. Other attribute mappings can change them.

From another protocol's initiator to a TL-UL target:

| Incoming behavior | TL-UL target behavior |
| --- | --- |
| AXI read or write burst | Aligned single-beat messages for each packet |
| AXI WSTRB or APB4 PSTRB | Write only selected bytes. A sparse word can use several messages |
| AHB-Lite transfer | Aligned Get or Put messages for its bytes |
| Denied or corrupt read response | Source receives a target error, with zero read data |
| Denied write response | Source receives a write error |
| ID and attribute information | Target source is zero. Attribute information has no bus ports |

A byte or halfword Get through an APB target still accesses its physical word.
The external device must permit that read granularity. See
[width conversion](width-conversion.md) for mixed endpoint widths and
[AHB transfers](ahb.md#ahb-target-transfers) for partial-write shaping.

[spec]: https://sifive.cdn.prismic.io/sifive/7bef6f5c-ed3a-4712-866a-1a2e0c6b7b13_tilelink_spec_1.8.1.pdf

