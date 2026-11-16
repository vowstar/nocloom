# TileLink TL-UH initiators

See [TileLink](tilelink.md) for endpoint fields and shared options.

## TL-UH initiators

Set `protocol: tl_uh` on an initiator. The port and the network use 32-bit data.
Use the shared [clock, reset and port rules](tilelink.md#clock-reset-and-ports).
For target fields, see [TL-UH targets](tilelink-uh-targets.md#tl-uh-targets).

| Field | Values | Default |
| --- | --- | --- |
| `data_width` | 32 bits | Required |
| `max_transfer_bytes` | Powers of two from 4 to 4096 bytes | 64 |
| `size_width` | 2 to 4 bits. It must encode the size of `max_transfer_bytes` | 3 |
| `source_width` | 0 to 16 bits | 4 |
| `sink_width` | 0 to 16 bits | 0 |
| `max_outstanding` | 1 to 64 messages | `transport.max_outstanding`, which defaults to 1 |

The size value is the base-two logarithm of the message bytes. For example,
a 64-byte message has size 6. A 3-bit size port encodes up to 128 bytes.
A larger `max_transfer_bytes` needs `size_width: 4`. The default size width
does not change with `max_transfer_bytes`. Every configuration accepts
1-byte and 2-byte accesses.

Addresses are byte addresses of 2 to 48 bits. The effective initiator
`address_width` must be at least `log2(max_transfer_bytes)`. For example,
an 8-bit address port permits a maximum of 256 bytes. A smaller address
width produces `NCL_TILELINK_PROFILE` before generation.

TL-UH initiators reject `id_width`, `len_width`, `access`, `narrow_bursts`,
user ports, pipe changes, a 64-bit network, nonzero scheduling levels,
shapers and error logs. Invalid TileLink fields produce
`NCL_TILELINK_PROFILE`. Other limits produce the applicable generic diagnostic.

```yaml
initiators:
  - {name: dma, clock_domain: main, protocol: tl_uh, data_width: 32,
     max_transfer_bytes: 256, size_width: 4, max_outstanding: 4}
```

Get has one A beat and `max(1, bytes / 4)` D beats. Put has that many A
beats and one AccessAck. All A control fields stay constant across a Put.
Data, mask and corrupt are sampled only on each handshake. An unaccepted
beat can be withdrawn or changed.

Each corrupt Put beat sends zero write strobes and makes the final AccessAck
denied. The port does not roll back the other writes.

For byte and halfword Puts, only mask bits within the addressed bytes
become write strobes. Other mask bits are ignored.

Messages of up to 4 bytes use one AXI INCR beat with size equal to A size.
Larger messages use full-word AXI INCR transactions.

| Message bytes | Transactions | Beats per transaction |
| --- | --- | --- |
| 8 to 1024 | 1 | Message bytes divided by 4 |
| 2048 | 2 | 256 |
| 4096 | 4 | 256 |

Each transaction starts 1024 bytes after the previous one. All write
results merge into one AccessAck, with the original source and size.
Reads retain their requested byte range through packet formation and width
conversion, subject to the target's physical read granularity.

| Local request | Response | Network access |
| --- | --- | --- |
| Intent param 0 or 1 with supported size | One successful HintAck | None |
| Intent with another param or unsupported size | One denied HintAck | None |
| ArithmeticData or LogicalData, all params | All size-dependent AccessAckData beats, denied and corrupt, with zero data | None |
| Get or Put larger than `max_transfer_bytes`, or not aligned to its size | Denied response after all A beats. Get returns all size-dependent beats with corrupt set and zero data | None |
| Opcode 6 or 7 | One denied AccessAck | None |

Atomic responses start after all A data beats have arrived. AccessAck and
HintAck always clear corrupt. Network read failures clear denied and set
corrupt with zero data only on each failed beat.

A D message owns the channel until its final handshake, including gaps in
network data. Write responses enter independent completion storage even
when D is stalled. A message slot and its saved source remain allocated
until the final D handshake. Different sources can complete out of order.
The next D owner is selected in round-robin slot order, starting after the
previous owner. A network read can be selected when its next response beat
is at the front of the internal read-response queue.

Several single-beat Gets can be in flight. A multibeat Get waits for all
other Gets to retire, and blocks other Gets until it retires.

A multibeat D message blocks new first A beats from its selection through its
final handshake. This block does not apply to AccessAck or HintAck responses.
A Put already in progress can continue. A master can present a source again
after its first D handshake. The port holds that new first A until the
original message retires.

Reads and writes share an internal network transaction capacity of
`min(64, max(4, max_outstanding))`, recorded as
`definition.tilelink.initiators.<name>.internal_transaction_capacity` in the
map. The internal AXI engine has that many request slots per direction.
Requests in these slots can wait for shared network capacity.

A 4096-byte message to one destination can issue four transactions without
waiting for write responses. The transactions of one message complete in
order. A change of destination can wait for earlier transactions to drain.
A Get D message ends only after all its read beats have handshaken.

