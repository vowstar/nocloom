# TileLink

Set `protocol: tl_ul` on an initiator or target. The interface has channels A
and D with 32-bit data. It supports single-beat Get, PutFullData and
PutPartialData, with AccessAck and AccessAckData responses. The rules use
[TileLink 1.8.1][spec], sections 3, 4, 6 and 7.

| Protocol value | Roles | Operations |
| --- | --- | --- |
| `tl_ul` | Initiator or target | Single-beat Get, PutFullData and PutPartialData of up to 4 bytes, with AccessAck and AccessAckData |
| `tl_uh` | Initiator or target | Get, PutFullData and PutPartialData of up to `max_transfer_bytes`. Initiators also complete Intent locally and deny atomic operations |

The field table and the Initiators, Targets and Mapping to other endpoints
sections describe TL-UL. The clock, reset and port rules apply to both
protocols. The option table covers both. See
[TL-UH initiators](tilelink-uh-initiators.md#tl-uh-initiators) and
[TL-UH targets](tilelink-uh-targets.md#tl-uh-targets) for their fields and
behavior.

See [TL-UL details](tilelink-ul.md),
[TL-UH initiators](tilelink-uh-initiators.md) and
[TL-UH targets](tilelink-uh-targets.md).

## Endpoint fields

This table describes TL-UL endpoints.

| Field | Meaning | Values | Default |
| --- | --- | --- | --- |
| `data_width` | A and D data bits | 32 bits | Required |
| `source_width` | A and D source bits | 0 to 16 bits | Initiator: 4. Target: 0, derived from its capacity of one |
| `size_width` | A and D size encoding bits | 2 to 4 bits | 2 |
| `sink_width` | D sink bits | 0 to 16 bits | 0 |
| `max_transfer_bytes` | Largest supported message | 4 bytes | 4 |
| Initiator `max_outstanding` | Shared read and write capacity | 1 to 64 requests, reads and writes combined | `transport.max_outstanding`, which defaults to 1 |
| Target `max_outstanding` | In-flight message capacity | 1 | 1 |
| Target `flows` | Target port sets | 1 | 1 |
| Target `fixed_bursts` | Incoming FIXED packet handling | `reject` or `single` | `reject` |
| Target `read_side_effects` | Preserve non-modifiable read byte ranges | Boolean | `false` |

Zero source or sink width omits that signal. The implicit source is then zero.
A wider target source port drives zero in all bits. D sink is zero on an
initiator and ignored on a target. A larger size port does not permit larger
TL-UL messages. Legal sizes remain 0, 1 and 2, for 1, 2 and 4 bytes.

The address is a byte address. Initiators accept 2 to 48 address bits. Targets
accept 2 to 32 local address bits. A mapping must hold at least one target
word. The network data width is 32 bits.

`id_width` and `len_width` are rejected. TL-UL uses `source_width` and has no
length port. Initiators reject `access`, `narrow_bursts`, user ports and changes
to port pipes. Targets reject `attributes` and user ports.

Nonzero scheduling levels with TileLink endpoints are rejected. TL-UL
initiators reject shapers and markers. An APB shaper can limit traffic to a
TL-UL target at level zero.
A network with error logs cannot have TL-UL initiators. Error logs cannot
observe TL-UL targets.
TL-UL sources cannot drive audit flags or access error log registers.

Unsupported field combinations produce `NCL_TILELINK_PROFILE` or the
applicable generic diagnostic.

```yaml
initiators:
  - {name: cpu, clock_domain: main, protocol: tl_ul, data_width: 32,
     source_width: 4, max_outstanding: 4}
targets:
  - {name: regs, clock_domain: main, protocol: tl_ul, data_width: 32,
     mappings: [{base: '0x0', size: '0x1000'}]}
```

## Errors and progress

The error mapping follows section 4.4, with the write limitation below.

| Event at a TL-UL initiator | D denied | D corrupt | Read data |
| --- | --- | --- | --- |
| Local rejection of a data-returning request | 1 | 1 on every beat | Zero |
| Network read error, including decode miss or `on_expiry: error` timeout | 0 | 1 | Zero |
| Any write error | 1 | 0 | Not used |
| Successful read or write | 0 | 0 | Read result |

Read denied is sent only when the port has accessed no target. Write denied
means that the write failed. Part of a write can already have reached a
target. Write denied does not guarantee that there were no side effects.
The network does not roll back completed accesses.

At a TileLink target, denied or corrupt read data becomes a target error with
zero data. A denied write becomes a target error. An AXI initiator receives
SLVERR for these errors with either value of `slverr_only`.

TileLink targets reject `timeout: {on_expiry: error, ...}`. A watchdog with
`on_expiry: report` can report expiry through `nl_t_<name>_timed_out` for
system recovery. It does not insert a replacement response.

Section 4.3 requires timeouts when bridging to buses that do not guarantee
progress. NocLoom accepts non-TileLink targets without such a timeout. Forward
progress then depends on those targets completing requests. A
[timeout](timeout-and-progress.md#target-timeouts) with `on_expiry: error`
answers requests when a non-TileLink target stops. A master must accept D
responses in finite time without waiting for later A handshakes. See the shared
[progress requirements](timeout-and-progress.md#shared-request-and-response-paths).

## Clock, reset and ports

Both ends of each TileLink interface must use the endpoint domain's clock,
reset and power. The network reset is active low. Invert the domain reset when
connecting an external active-high TileLink reset. Hold valid low for at least
100 reset cycles, as section 3.2.2 requires.

Reset all domains together. An isolated reset requires no traffic across its
boundary. Internal clock domain crossings use the network's crossing
and reset rules. The domain clock can be gated through the endpoint's normal
`clock_gating` setting.

Ports use `nl_i_<name>_a_opcode` and `nl_t_<name>_a_opcode`. The same prefix
applies to other A and D signals.

D outputs come from local state or constants. Handshake outputs have no
combinational dependency on external handshake inputs. TL-UH A ready also
uses the offered opcode, size and source to check admission.

| Output | TileLink information |
| --- | --- |
| Map ports | Signal widths and directions |
| Map `definition.tilelink` | Each endpoint's effective widths, maximum message size and capacity |
| IP-XACT | Plain model ports, without an AMBA bus interface mapping |

## Option table

Supported means implemented within the limits above. Rejected means that the
definition has a diagnostic. Not applicable describes a constant or runtime
response for behavior that has no matching network operation.

TL-UH initiators deny atomic operations and do not conform to TL-UH.
TL-UH targets send only Get, PutFullData and PutPartialData messages.

| Level | Option | Class | Reason or behavior | Sections |
| --- | --- | --- | --- | --- |
| TL-UL | Get | Supported | Single-beat read | 7.2.1 |
| TL-UL | PutFullData | Supported | Single-beat write with its size mask | 7.2.2 |
| TL-UL | PutPartialData | Supported | Single-beat write with any subset of its size mask | 7.2.3 |
| TL-UL | AccessAck | Supported | One write response | 7.2.4 |
| TL-UL | AccessAckData | Supported | One read response | 7.2.5 |
| TL-UL | Source | Supported | Initiator transaction ID. Target has one source in flight | 6.4 |
| TL-UL | Size | Supported | 0, 1 or 2 with natural alignment | 4.5, 7.2 |
| TL-UL | Mask | Supported | One bit per byte, within the active lanes | 4.5 |
| TL-UL | A corrupt | Supported | A corrupt write is denied without access. Target drives zero | 4.4, 7.2.2, 7.2.3 |
| TL-UL | D corrupt | Supported | Read error flag. Zero on AccessAck | 4.4, 7.2.4, 7.2.5 |
| TL-UL | Denied | Supported | Error mapping with the write side-effect limitation above | 4.4 |
| TL-UL | Sink | Not applicable | Initiator drives zero. Target ignores it | 6.4, 7.2.4, 7.2.5 |
| TL-UL | Param | Not applicable | Outputs are zero. Reserved input values are ignored | 7.2 |
| TL-UL | Multiple beats | Not applicable | Larger runtime requests are denied without access | 7.2 |
| TL-UL | ArithmeticData, LogicalData | Not applicable | Runtime requests are denied without access | 8.2.1, 8.2.2 |
| TL-UL | Intent, HintAck | Not applicable | Runtime Intent with any param is denied with HintAck without access | 8.2.3, 8.2.4 |
| TL-UH | Get | Supported | One A beat and size-dependent D beats | 7.2.1, 8.3 |
| TL-UH | PutFullData | Supported | Size-dependent A beats and one AccessAck | 7.2.2, 8.3 |
| TL-UH | PutPartialData | Supported | Per-beat masks and one AccessAck | 7.2.3, 8.3 |
| TL-UH | ArithmeticData | Not applicable | Local denied AccessAckData after all A beats | 8.2.1 |
| TL-UH | LogicalData | Not applicable | Local denied AccessAckData after all A beats | 8.2.2 |
| TL-UH | Intent | Supported on initiators | Local HintAck, param 0 or 1 succeeds | 8.2.3 |
| TL-UH | AccessAck, AccessAckData | Supported | One message owns D until its last handshake | 7.2.4, 7.2.5 |
| TL-UH | HintAck | Supported on initiators | One response to a local Intent | 8.2.4 |
| TL-UH | Source and size | Supported | Initiators retain source through the last D handshake. Targets retain source through packet retirement | 6.4, 8.3 |
| TL-UH | Mask | Supported | Per-beat byte mask, including zero on PutPartialData | 4.5, 8.3 |
| TL-UH | Corrupt and denied | Supported | Initiators map network read errors to corrupt without denied. Targets receive denied and corrupt as target errors | 4.4 |
| TL-UH | Bursts | Supported | Naturally aligned power-of-two messages | 8.3 |
| TL-C | B, C and E channels and coherent operations | Rejected | No protocol value or ports. Unknown fields are rejected | 9 |

[spec]: https://sifive.cdn.prismic.io/sifive/7bef6f5c-ed3a-4712-866a-1a2e0c6b7b13_tilelink_spec_1.8.1.pdf
