# TL-UH initiators

This page covers TileLink TL-UH initiator fields, message admission and completion.

Set `protocol: tl_uh` on an initiator. Use the shared
[fields](tilelink.md#endpoint-fields), [size encoding](tilelink.md#tl-uh-size-encoding)
and [port rules](tilelink.md#clock-reset-and-ports).
Set `atomic: true` to accept [atomic messages](#atomic-messages). Without it
the initiator denies atomic messages, so it does not conform to TL-UH.

The effective `address_width` must be at least `log2(max_transfer_bytes)`.
For example, an 8-bit address port permits a maximum of 256 bytes. A smaller
address width within the allowed range produces `NCL_TILELINK_PROFILE`
before generation.

```yaml
initiators:
  - {name: dma, clock_domain: main, protocol: tl_uh, data_width: 32,
     max_transfer_bytes: 256, size_width: 4, max_outstanding: 4}
```

## Messages

Get has one A beat and `max(1, bytes / w)` D beats. `w` is the port data
width in bytes, 4 or 8. Put has that many A beats and one AccessAck. Keep A
control fields constant across a Put. Data, mask and corrupt are sampled only
on each handshake. An unaccepted beat can be withdrawn or changed.

Each corrupt Put beat sends zero write strobes and makes the final AccessAck
denied. The port does not roll back the other writes.

For byte and halfword Puts, only mask bits within the addressed bytes
become write strobes. Other mask bits are ignored.

Get, PutFullData and PutPartialData use naturally aligned power-of-two
messages (sections 7.2.1 to 7.2.3 and 8.3). PutPartialData accepts a separate
byte mask on every beat, including zero (section 4.5).

Messages of up to one port word use one AXI INCR beat with size equal to A size.
Larger messages use full-word AXI INCR transactions.

| Port data width | Bytes per transaction | Transactions for 4096 bytes |
| --- | --- | --- |
| 32 bits | Up to 1024 | 4 |
| 64 bits | Up to 2048 | 2 |

Each transaction has at most 256 beats. All write results merge into one
AccessAck, with the original source and size.
Reads retain their requested byte range through packet formation and width
conversion, subject to the target's physical read granularity.

## Atomic messages

With `atomic: true` the initiator accepts ArithmeticData and LogicalData
(sections 8.2.1 and 8.2.2). It sends each message as one
[AXI5 atomic transaction](axi5-atomic.md) to a target with `atomic: target`
or `atomic: network`. The transaction returns a write response and read data
with the old value.

```yaml
initiators:
  - {name: cpu, clock_domain: main, protocol: tl_uh, data_width: 64,
     atomic: true}
targets:
  - {name: ram, clock_domain: main, protocol: tl_uh, data_width: 64,
     atomic: target, mappings: [{base: '0x0', size: '0x10000'}]}
```

| Message | Param | Atomic transaction |
| --- | --- | --- |
| ArithmeticData | MIN (0) | AtomicLoad SMIN |
| ArithmeticData | MAX (1) | AtomicLoad SMAX |
| ArithmeticData | MINU (2) | AtomicLoad UMIN |
| ArithmeticData | MAXU (3) | AtomicLoad UMAX |
| ArithmeticData | ADD (4) | AtomicLoad ADD |
| LogicalData | XOR (0) | AtomicLoad EOR |
| LogicalData | OR (1) | AtomicLoad SET |
| LogicalData | AND (2) | AtomicLoad CLR |
| LogicalData | SWAP (3) | AtomicSwap |

For AND, the initiator sends AtomicLoad CLR with the inverted operand.

| Rule | Value |
| --- | --- |
| Size | 1, 2, 4 or 8 bytes, at most `max_transfer_bytes` |
| Address | Aligned to the size |
| Mask | Exactly the bytes of the message, on every A beat |
| Param | 0 to 4 for ArithmeticData, 0 to 3 for LogicalData |
| Corrupt | Clear on every A beat |
| Byte order | Little-endian |
| Beats | One A beat and one D beat. An 8-byte message on a 32-bit port has two of each |
| Network request | Sent after the last A beat |
| In flight | One atomic message. The first A beat of the next ArithmeticData or LogicalData waits until the D message of the previous one ends |
| Write data | Puts and atomic messages share one write path. The first A beat of one waits while an earlier one still sends write data. Gets with other sources continue |

D starts when B and every R beat have arrived.

| Result | D beats |
| --- | --- |
| Success | The old value, with denied and corrupt clear |
| Error on B | Every beat is denied and corrupt with zero data |
| Error on an R beat only | That beat is corrupt with zero data. Denied stays clear |

## Local responses

| Local request | Response | Network access |
| --- | --- | --- |
| Intent param 0 or 1 with supported size | One successful HintAck | None |
| Intent with another param or unsupported size | One denied HintAck | None |
| ArithmeticData or LogicalData without `atomic: true` | D starts only after the last A beat handshake. All size-dependent AccessAckData beats are denied and corrupt with zero data | None |
| Atomic message that breaks a rule of the [rule table](#atomic-messages) | The same denied AccessAckData beats | None |
| Atomic message to a target with `atomic: none`, or to an unmapped address also with `default_target` set | The same denied AccessAckData beats | None |
| Get or Put larger than `max_transfer_bytes`, or not aligned to its size | Denied response after all A beats. Get returns all size-dependent beats with corrupt set and zero data | None |
| Opcode 6 or 7 | One denied AccessAck | None |

The Intent and HintAck operations are in sections 8.2.3 and 8.2.4.
ArithmeticData and LogicalData are in sections 8.2.1 and 8.2.2.

AccessAck and HintAck always clear corrupt. For a network read error, the
failed beats have zero data and corrupt set. Denied stays clear (section 4.4).

## Ordering and capacity

Each response message owns D until its final handshake, including gaps in
network data. Sections 7.2.4 and 7.2.5 describe AccessAck and AccessAckData.

Write responses enter independent completion storage even when D is stalled.
A message slot and its saved source remain allocated until the final D
handshake (sections 6.4 and 8.3). Different sources can complete out of order.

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

A 4096-byte message to one destination can issue its transactions without
waiting for write responses. The transactions of one message complete in
order. A change of destination can wait for earlier transactions to drain.
