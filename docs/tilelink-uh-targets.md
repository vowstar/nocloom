# TileLink TL-UH targets

See [TileLink](tilelink.md) for endpoint fields and shared options.

## TL-UH targets

Set `protocol: tl_uh` on a target. The port and the network use 32-bit data.
The target sends Get, PutFullData and PutPartialData. It sends no Intent or
atomic operations. Use the shared
[clock, reset and port rules](tilelink.md#clock-reset-and-ports).

| Field | Values | Default |
| --- | --- | --- |
| `data_width` | 32 bits | Required |
| `max_transfer_bytes` | Powers of two from 4 to 4096 bytes | 64 |
| `max_outstanding` | 1 to 16 packets in flight, reads and writes combined | 1 |
| `source_width` | At least ceil(log2(max_outstanding)), at most 16 bits | ceil(log2(max_outstanding)), zero for one context |
| `size_width` | 2 to 4 bits, sufficient to encode the maximum size | 3 |
| `sink_width` | 0 to 16 bits | 0 |
| `flows` | 1 | 1 |
| `fixed_bursts` | `reject` or `single` | `reject` |
| `read_side_effects` | Boolean | `false` |

Set `size_width: 4` for a maximum above 128 bytes.

Addresses are byte addresses of 2 to 32 local address bits. Mappings must
align their base, size and local address to `max_transfer_bytes`.
Targets reject `id_width`, `len_width`, exclusive monitors, attribute ports,
user ports and nonzero scheduling levels. Error logs cannot observe TL-UH
targets. Invalid TileLink fields, unaligned mappings and exclusive monitors
produce `NCL_TILELINK_PROFILE`. Other limits produce the applicable generic
diagnostic.

Each packet owns one context until its last network response is accepted.
The context number is its TileLink source, with zeroes in any extra high bits.
Each packet has at most one TileLink message in flight. The source remains
reserved between that packet's messages and through network backpressure.

Independent read keys can issue Get messages concurrently. Reads with the same
network entry, flow and AXI ID wait for the preceding packet to retire. Writes
keep their acceptance order across all messages of each packet. Only the
earliest unfinished write packet can send Put messages. A Put owns A through its
final beat. While a write waits for Ack, independent Gets can use A.

The first accepted D beat selects its owner through the final D beat.

With more than one context, read responses from independent packets can
alternate at TileLink message boundaries. All response words of one message
stay together, including gaps between valid words. A write response waits
until that group ends.

The target covers each received byte interval with aligned power-of-two
messages. Each block fits the remaining interval, mapping and maximum size.
Messages use bytes from one network packet.

An aligned AXI128 request with 256 beats can form one 4096-byte target
message. A TL32 4096-byte ingress message first splits into four internal
transactions and can form four 1024-byte target messages. Reads access no
bytes outside that interval.

Set `read_side_effects: true` to preserve non-modifiable AXI read byte ranges
during packet formation. An unaligned INCR interval ends at the beat-aligned
start plus the original beat count times the beat size.

Packet formation and target messages keep the WRAP tail before the head. With
`fixed_bursts: single`, every repeated beat still causes its own access. With
read side effects enabled, non-modifiable WRAP runs use exact blocks.

A single complete active write range can use PutFullData. Other writes use
PutPartialData. Writes with packet transfers smaller than 4 bytes keep each
word in separate messages. Writes with 4-byte packet transfers can use
multibeat messages.

An independent zero-mask word causes no target access. Zero-mask beats inside
a multibeat Put are sent. `a_param` and `a_corrupt` are zero. Unselected data
bytes are zero.

The target accepts AccessAck before the last A beat, including the first A
handshake cycle. It stores the Ack independently of read data. The target sends
the remaining A beats after an early denied Ack. D ready does not depend on A
ready. The next message starts after both A and D complete.

A denied read receives all expected D beats and returns zero data and a
target error. Corrupt without denied fails only that beat. Write denied
merges into the packet's write response. Response length follows the saved
request, independent of the received D size or opcode. Interface checkers
report invalid external responses.

`timeout.on_expiry: error` is rejected. With `on_expiry: report`, expiry
sets `timed_out` and retains all pending work until normal completion or
common reset. It inserts no replacement response.
