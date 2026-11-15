# TileLink TL-UH initiators

See [TileLink](tilelink.md) for endpoint fields and shared options.

## TL-UH initiators

Set `protocol: tl_uh` on an initiator. The network and the port use 32-bit
data. TL-UH targets are rejected with `NCL_UNSUPPORTED_PROTOCOL`.

| Field | Values | Default |
| --- | --- | --- |
| `data_width` | 32 bits | Required |
| `max_transfer_bytes` | Powers of two from 4 to 1024 bytes | 64 |
| `size_width` | 2 to 4 bits. It must encode the size of `max_transfer_bytes` | 3 |
| `source_width` | 0 to 16 bits | 4 |
| `sink_width` | 0 to 16 bits | 0 |
| `max_outstanding` | 1 to 64 messages | `transport.max_outstanding`, which defaults to 1 |

The size value is the base-two logarithm of the message bytes. For example,
a 64-byte message has size 6. A 3-bit size port encodes up to 128 bytes.
A larger `max_transfer_bytes` needs `size_width: 4`. The default size width
does not change with `max_transfer_bytes`. Every configuration accepts
1-byte and 2-byte accesses.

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

Messages of up to 4 bytes use one AXI INCR beat with size equal to A size.
Messages of 8 to 1024 bytes use one full-word AXI INCR transaction. Reads
retain their requested byte range through packet formation and width
conversion, subject to the target's physical read granularity.

| Local request | Response | Network access |
| --- | --- | --- |
| Intent param 0 or 1 with supported size | One successful HintAck | None |
| Intent with another param or unsupported size | One denied HintAck | None |
| ArithmeticData or LogicalData, all params | All size-dependent AccessAckData beats, denied and corrupt, with zero data | None |
| Unsupported size | Consume the request and return its full response | None |

Atomic responses start after all A data beats have arrived. AccessAck and
HintAck always clear corrupt. Network read failures clear denied and set
corrupt with zero data only on each failed beat.

A D message owns the channel until its final handshake, including gaps in
network data. Write responses enter independent completion storage even
when D is stalled. A message slot and its saved source remain allocated
until the final D handshake. Different sources can complete out of order.

Several single-beat Gets can be in flight. A multibeat Get waits for all other
Gets to retire, and blocks other Gets until it retires. A multibeat D message
blocks new first A beats from its selection through its final handshake.

A Put already in progress can continue. A master can present a source again
after its first D handshake. The port holds that new first A until the
original message retires.
