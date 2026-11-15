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
| `max_transfer_bytes` | Powers of two from 4 to 1024 bytes | 64 |
| `max_outstanding` | One packet in flight, reads and writes combined | 1 |
| `source_width` | 0 to 16 bits | 0 |
| `size_width` | 2 to 4 bits, sufficient to encode the maximum size | 3 |
| `sink_width` | 0 to 16 bits | 0 |
| `flows` | 1 | 1 |
| `fixed_bursts` | `reject` or `single` | `reject` |
| `read_side_effects` | Boolean | `false` |

Larger maxima and capacities produce `NCL_TILELINK_PROFILE`. Mappings must
align their base, size and local address to `max_transfer_bytes`.
Targets reject `id_width`, `len_width`, exclusive monitors, attribute ports,
user ports and nonzero scheduling levels. Error logs cannot observe TL-UH
targets. Invalid TileLink fields, unaligned mappings and exclusive monitors
produce `NCL_TILELINK_PROFILE`. Other limits produce the applicable generic
diagnostic.

Each packet owns the context until its last network response leaves. Each
packet has at most one TileLink message in flight. Source is zero, including
when the source port is wider. It stays reserved until the packet's last
network response is accepted.

The target covers each received byte interval with aligned power-of-two
messages. Each block fits the remaining interval, mapping and maximum size.
Reads access no bytes outside that interval.

Set `read_side_effects: true` to preserve non-modifiable AXI read byte ranges
during packet formation. An unaligned INCR interval ends at the beat-aligned
start plus the original beat count times the beat size.

Packet formation and target messages keep the WRAP tail before the head. With
`fixed_bursts: single`, every repeated beat still causes its own access. With
read side effects enabled, non-modifiable WRAP runs use exact blocks.

A single complete active write range can use PutFullData. Other writes use
PutPartialData. An independent zero-mask word causes no target access. Writes
with packet transfers smaller than 4 bytes keep each word in separate
messages.

Writes with 4-byte network beats can use multibeat messages. Zero-mask beats
inside a multibeat Put are sent. `a_param` and `a_corrupt` are zero.
Unselected data bytes are zero.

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
