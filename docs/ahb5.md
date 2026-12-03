# AHB5

Set `protocol: ahb5` on either endpoint. AHB5 follows the transfer, burst,
wait, ordering, ready and two-cycle ERROR rules in [AHB](ahb.md). Targets
require `attributes: amba` and one-bit HRESP. Exclusive and Shareable writes
can wait for the target response and report its error on the last beat, even
when bufferable. A beat is one AHB transfer. A word is one data bus width of
the target.

## Basic properties

| Field in the optional `ahb5` object | Values | Default |
| --- | --- | --- |
| `hprot_width` | 4 or 7 bits | 4 |
| `hnonsec` | Boolean, includes HNONSEC when true | `false` |
| `hmaster_width` | 0 to 32 bits | 0, no HMASTER port |
| `exclusive` | Boolean, initiators only, includes HEXCL and HEXOKAY when true | `false` |

Other protocols reject the object, including explicit defaults. Unsupported
values and per-bit attribute maps produce `NCL_AHB5_PROPERTIES`. A target
takes HEXCL and HEXOKAY from `exclusive: target`. HMASTLOCK returns ERROR
without target access. Multi-manager arbitration, HSPLIT and full RETRY/SPLIT
are unsupported.

HMASTER is an initiator input and a target output, preserved through packet
splitting, width conversion and clock crossings. A nonzero target width must
hold all reaching initiator values, with zero extension where needed.
Endpoints with width zero omit the port. Sources without HMASTER supply zero
for the source bits. A [target monitor](#ahb5-exclusive-transfers) adds the
owner flags above them. HMASTER does not select routes or arbitration.

HNONSEC is an initiator input and a target output. It maps to AxPROT[1],
with 0 for Secure and 1 for Non-secure. AHB sources without an HNONSEC input
supply 1. AXI sources supply AxPROT[1].

## Protection and memory types

AHB5 pairs preserve HPROT. Four-bit sources extend HPROT[4] from HPROT[3]
and set HPROT[6:5] to zero. Four-bit targets use the low four bits.

| Attribute | AHB to AXI4 | AXI4 to AHB5 |
| --- | --- | --- |
| HPROT[0], Data | Invert into AxPROT[2] | Invert AxPROT[2] |
| HPROT[1], Privileged | AxPROT[0] | AxPROT[0] |
| HPROT[2], Bufferable | AxCACHE[0] | AxCACHE[0]. Seven-bit targets use zero for AxCACHE `0011` |
| HPROT[3], Modifiable | AxCACHE[1] | AxCACHE[1] |
| HPROT[4], Lookup | ARCACHE[3], AWCACHE[2] | AxCACHE[2] OR AxCACHE[3] |
| HPROT[5], Allocate | ARCACHE[2], AWCACHE[3] | ARCACHE[2] on reads, AWCACHE[3] on writes |
| HPROT[6], Shareable | No AXI4 port. See [AxDOMAIN conversion](ace5-lite.md#initiators-and-targets-without-the-signals) | Zero |

For four-bit AHB, Lookup follows HPROT[3] and Allocate is zero.
Seven-bit HPROT[6:2] permits only the memory types below. Other encodings
must not be driven. Shareable writes wait for target completion and errors.

| Memory type | HPROT[6:2] (decimal) |
| --- | --- |
| Device without early response | 0 |
| Device with early response | 1 |
| Normal non-cacheable | 2, 18 |
| Write-through | 6, 14, 22, 30 |
| Write-back | 7, 15, 23, 31 |

On seven-bit targets, AxCACHE `0011` maps to Normal non-cacheable.
With AxPROT `000`, it gives HPROT `0001001`. Four-bit targets map
AxCACHE[1:0] directly to HPROT[3:2], giving `1101` for that request.
Reads use ARCACHE and ARPROT. Writes use AWCACHE and AWPROT.

The map records protocol `ahb5` and lists `hprot_width`, `hnonsec`,
`hmaster_width` and an initiator's `exclusive: true` in
`definition.ahb5_properties`.
IP-XACT uses the AMBA3 AHBLite subset and maps four-bit HPROT on the bus.
Seven-bit HPROT, HNONSEC, HMASTER, HEXCL, HEXOKAY, HAUSER, HWUSER, HRUSER and
HBUSER are plain model ports outside that mapping.

## AHB5 exclusive transfers

| Field | Endpoint | Values | Effect |
| --- | --- | --- | --- |
| `ahb5.exclusive` | Initiator | `true` or `false`, default `false` | `true` adds the HEXCL input and the HEXOKAY output |
| `exclusive` | Target | `none`, `network` or `target` | `network` puts a monitor in the network. `target` gives an AHB5 target its own monitor with the HEXCL output and the HEXOKAY input |
| `exclusive_owner_flags` | Target | Names from `transport.user_flags` | The flag values are the owner. Required with `exclusive: target` |
| `ahb5.hmaster_width` | Target with `exclusive: target` | At least the owner flag count plus the widest reaching HMASTER | HMASTER carries the owner |

`ahb5.exclusive: true` on a target produces `NCL_AHB5_PROPERTIES`. Missing owner
flags or a narrow HMASTER produce `NCL_TARGET_EXCLUSIVE`. These initiator and
target entries give one initiator exclusive transfers to a target with a network
monitor.

```yaml
initiators:
  - {name: cpu, clock_domain: main, protocol: ahb5, data_width: 32,
     ahb5: {hmaster_width: 4, exclusive: true}}
targets:
  - {name: ram, clock_domain: main, protocol: ahb5, data_width: 32,
     attributes: amba, exclusive: network,
     mappings: [{base: "0x1000", size: "0x1000"}]}
```

HEXCL is an address phase signal. It has an effect only with NONSEQ and SEQ.

| Transfer with HEXCL | Result |
| --- | --- |
| NONSEQ with HBURST SINGLE or INCR | One exclusive beat. SINGLE can use an HSIZE narrower than the bus. A narrow INCR returns ERROR as on AHB-Lite |
| NONSEQ with another HBURST, a SEQ, or HMASTLOCK | ERROR without target access |
| To a target with `exclusive: none` | A normal transfer. HEXOKAY stays low |
| To a target with exclusive support, an address not aligned to HSIZE or a size above the [exclusive limit](exclusive-access.md#exclusive-shape-and-monitor-rules) of the target | ERROR without target access |

An exclusive write waits for its response even when HPROT marks it
bufferable. When an exclusive transfer gets EXOKAY, HEXOKAY is high with
HREADYOUT in its last cycle. An exclusive write gets EXOKAY when it updates
the target. A failed exclusive write completes with OKAY and HEXOKAY low.
[Exclusive access](exclusive-access.md) gives the read rules.

ERROR has priority over HEXOKAY. HEXOKAY is low in both ERROR cycles, also
when the target asserts HEXOKAY with ERROR.

A network monitor takes the initiator and its AxID as the owner of a
reservation. For an AHB5 initiator, HMASTER replaces the AxID. Transfers with
different HMASTER values from one initiator have separate reservations.

AHB5 and AXI initiators share the monitor and its reservations at each
target. An ordinary write or a matching exclusive write clears overlapping
reservations. With
`exclusive_owner_flags`, the flag values are the owner, as for AXI
initiators.

An AHB5 target with `exclusive: target` has a target monitor.

| Target signal | Value |
| --- | --- |
| HEXCL | High in the address phase of an exclusive transfer |
| HMASTER | Top bits: the owner flags, the first name in lexical order lowest. Low bits: the source HMASTER, zero-extended |
| HEXOKAY | Read in the last cycle of the transfer. With OKAY, it makes the response EXOKAY |

An exclusive access to this target is one beat of at most one word. Other
exclusive shapes return SLVERR to an AXI initiator and ERROR to an AHB
initiator, without target access. An exclusive write from an AXI initiator
whose write strobes do not cover its beat completes with OKAY without target
access. HEXOKAY on a normal transfer has no effect.

## AHB5 user signals

| Field | Endpoint | AHB5 port | Range | Diagnostic |
| --- | --- | --- | --- | --- |
| `user_width` | Initiator | HAUSER input | 0 to 128, default 0 | `NCL_AHB5_USER_WIDTH` |
| `user` | Target | HAUSER output, low bit first | 0 to 128 entries, default empty | `NCL_AHB5_USER_WIDTH` |
| `data_user_width` | Both | HWUSER and HRUSER | 0, or data bytes times `transport.data_user_bits_per_byte` | `NCL_DATA_USER_WIDTH` |
| `response_user_width` | Both | HBUSER output at an initiator, input at a target | 0 to 16, default 0 | `NCL_AHB5_USER_WIDTH` |

A zero width removes the port. HWUSER is an input at an initiator and an
output at a target. HRUSER has the opposite direction. The `ahb5` object has
no user width fields: `hauser_width`, `hwuser_width`, `hruser_width` and
`hbuser_width` produce `NCL_SCHEMA_UNKNOWN_FIELD`.

```yaml
transport: {user_flags: [trace], data_user_bits_per_byte: 2}
initiators:
  - {name: cpu, clock_domain: main, protocol: ahb5, data_width: 32,
     user_width: 1, data_user_width: 8, user_flags: {trace: "user[0]"}}
targets:
  - {name: ram, clock_domain: main, protocol: ahb5, data_width: 32,
     attributes: amba, user: [trace], data_user_width: 8,
     mappings: [{base: "0x1000", size: "0x1000"}]}
```

Declare request flags in `transport.user_flags`. An initiator's `user_flags`
select HAUSER bits by index, as for AxUSER and PAUSER. A fixed-length burst
uses the HAUSER of its first transfer for all its transfers. A target `user`
bit selects a constant or a flag, optionally inverted. A target drives HAUSER
with the other address phase signals.

A group is the user bits of one data byte, `transport.data_user_bits_per_byte`
bits. Byte `b` uses the group at bits `k*b` to `k*b+k-1`. An initiator samples
HWUSER with HWDATA and keeps the groups of the bytes that HADDR and HSIZE
select. Its HRUSER holds the groups of those bytes when a read completes with
OKAY. A target drives HWUSER in each write data phase with the groups of the
bytes of that transfer, and zero for the other bytes. It reads HRUSER with
HRDATA for the bytes of each read transfer.

| Width conversion | Data user rule |
| --- | --- |
| Same width | Each group keeps its byte position |
| Initiator wider than the target | Each target transfer carries the groups of its bytes. Read groups gather back into the initiator beat |
| Initiator narrower than the target | If the route merges write beats, each byte keeps its group in the target word. Otherwise each transfer carries its own groups. A read beat takes the groups of its own bytes |
| APB5 endpoint on the other side | The [APB5 data user rules](user-signals.md#data-user-groups) apply |

Write strobes that split a word into several AHB transfers keep each group
with its byte. Packet splitting, clock domain crossings and pipes do the same.
A read that completes with ERROR returns zero in every HRUSER bit. Endpoints
without data user ports follow the
[data user rules](user-signals.md#data-user-groups).

HBUSER uses `transport.response_user_bits` like PBUSER. A zero transport
width gives zero on the initiator port. Each width conversion keeps low bits
and zero-extends wider fields. The first physical completion of a target
packet sets that packet's response user value, including when a beat splits
into multiple AHB transfers. An ERROR completion contributes zero. Local
responses, including timeout responses, return zero.

A read returns the response user value of its packet with HREADYOUT and
OKAY. A fixed length write returns the final packet's value on its final beat.
Its earlier write beats drive zero. An undefined length INCR write has one
piece for each beat, so each beat returns the value of its own piece. Idle
cycles, wait cycles and ERROR cycles drive zero. With
HBUSER and a nonzero transport response width, the final write beat waits
for the target response even when HPROT marks the write bufferable.

The rules follow [AMBA AHB, IHI 0033C, sections 3.8 to 3.10 and chapters 10
and 11][ahb5-spec] and [AMBA AXI, IHI 0022E, table A4-5][axi-memory].

[ahb5-spec]: https://documentation-service.arm.com/static/6141bf0d674a052ae36ca811
[axi-memory]: https://documentation-service.arm.com/static/5f915b62f86e16515cdc3b1c
