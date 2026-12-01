# AXI5 interfaces

`protocol: axi5` gives an initiator or a target an AXI5 port. The basis is the
AMBA AXI Protocol Specification, IHI 0022 Issue L. An `axi5` endpoint has the
fields and the ports of an `axi4` endpoint. Its `axi5` object declares the AXI5
properties of the port. Without the object, the endpoint takes the defaults and
the generated Verilog is the same as for `axi4`.

```yaml
initiators:
  - {name: cpu, clock_domain: main, protocol: axi5, data_width: 64,
     axi5: {max_transaction_bytes: 64}}
```

The `axi5` object on a protocol other than `axi5` and `ace5_lite` gives
`NCL_AXI5_PROPERTIES`. An `ace5_lite` endpoint takes the same object with other
defaults, see [ACE5-Lite interfaces](ace5-lite.md).

## Fields

Each field declares one or more properties of the specification. A value that
the network does not support gives `NCL_AXI5_UNSUPPORTED`. A value outside the
range gives `NCL_AXI5_PROPERTIES`.

| Field | Property | Values | Default |
| --- | --- | --- | --- |
| `mpam` | MPAM_Support, MPAM_WIDTH | `none`, `partid_9`, `partid_12` | `none` |
| `subsystem_id_width` | SUBSYSID_WIDTH | 0 to 8 | 0 |
| `subsystem_id` | None. The AxSUBSYSID value of an initiator without the port | 0 to 255 | None |
| `nsaid` | NSAccess_Identifiers | Boolean | `false` |
| `pbha` | PBHA_Support | Boolean | `false` |
| `trace` | Trace_Signals | Boolean | `false` |
| `poison` | Poison | Boolean | `false` |
| `unique_id` | Unique_ID_Support | Boolean | `false` |
| `write_loop_width` | Loopback_Signals, LOOP_W_WIDTH | 0 to 8 | 0 |
| `read_loop_width` | Loopback_Signals, LOOP_R_WIDTH | 0 to 8 | 0 |
| `prot` | PROT_Present | Boolean | `true` |
| `priv_inst` | INSTPRIV_Present | Boolean | `false` |
| `pas_width` | PAS_WIDTH | 0 or 1. 2 and 3 are unsupported | 0 |
| `cache` | CACHE_Present | Boolean | `true` |
| `shareable` | Shareable_Transactions | Boolean | `false`, `true` on `ace5_lite` |
| `write_snoop_width` | AWSNOOP_WIDTH | 0 or 4. 5 is unsupported | 0, 4 on `ace5_lite` |
| `read_snoop_width` | ARSNOOP_WIDTH | 0 or 4 | 4 on `ace5_lite` or with `cmo_on_read`. Otherwise 0 |
| `consistent_decerr` | Consistent_DECERR | Boolean | `false` |
| `max_transaction_bytes` | Max_Transaction_Bytes | Power of two from 64 to 4096 | 4096 |
| `regular_only` | Regular_Transactions_Only | Boolean | `false` |
| `wrap_line_only` | Wrap_CLS_Modifiable | Boolean | `false` |
| `no_fixed_bursts` | Fixed_Burst_Disable | Boolean | `false` |
| `device_normal_independence` | Device_Normal_Independence | Boolean | `false` |
| `interface_check` | Check_Type | `none`, `data`, `all` | `none` |
| `cmo_on_read` | CMO_On_Read | Boolean | `false`. Issue L, Table A9.10, gives `true` |
| `untranslated` | Untranslated_Transactions, SECSID_WIDTH, BRESP_WIDTH, RRESP_WIDTH | `none`, `v1`, `v2`, `v3`, `v4` | `none` |
| `sid_width` | SID_WIDTH | 0 to 32 | 0 |
| `ssid_width` | SSID_WIDTH | 0 to 20 | 0 |
| `mmu_flow` | MMUFLOW_Present | Boolean | `false` |
| `mte` | MTE_Support | `none`, `basic`, `simplified`, `standard` | `none` |
| `atomic` | Atomic_Transactions | Boolean | `false` on an initiator. Follows target `atomic` |

`prot: true` excludes `priv_inst` and `pas_width` (Issue L, A4.5.1).
`shareable`, `write_snoop_width` and `read_snoop_width` add the AxDOMAIN and
AxSNOOP ports of [shareable transactions](ace5-lite.md).
`cmo_on_read` enables [read cache maintenance](ace5-lite.md#read-cache-maintenance).
See [interface checks](axi5-interface-checks.md) for check groups,
[untranslated transactions](axi5-untranslated.md) for MMU signals and TRANSFAULT,
and [memory tagging](axi5-mte.md) for MTE levels, ports and rules.
See [atomic transactions](axi5-atomic.md) for `AWATOP`, target modes and limits.

These fields accept only their default value. Other values in the range give
`NCL_AXI5_UNSUPPORTED`.

| Field | Property | Values | Default |
| --- | --- | --- | --- |
| `cache_line_bytes` | Cache_Line_Size | Power of two from 16 to 2048 | 64 |
| `wakeup` | Wakeup_Signals | Boolean | `false` |
| `qos_accept` | QoS_Accept | Boolean | `false` |
| `busy` | Busy_Support | Boolean | `false` |
| `read_chunking` | Read_Data_Chunking, RCHUNKNUM_WIDTH, RCHUNKSTRB_WIDTH | Boolean | `false` |
| `unstash_translation` | UnstashTranslation_Transaction | Boolean | `false` |
| `rme` | RME_Support | Boolean | `false` |
| `gdi` | GDI_Support | Boolean | `false` |
| `mec` | MEC_Support, MECID_WIDTH | Boolean | `false` |
| `cache_stash` | Cache_Stash_Transactions, STASHNID_Present, STASHLPID_Present | `none`, `basic`, `full` | `none` |
| `cmo_on_write` | CMO_On_Write, AWCMO_WIDTH | Boolean | `false` |
| `write_plus_cmo` | Write_Plus_CMO | Boolean | `false` |
| `persist_cmo` | Persist_CMO | Boolean | `false` |
| `storage_cmo` | Storage_CMO | Boolean | `false` |
| `prefetch` | Prefetch_Transaction | Boolean | `false` |
| `write_zero` | WriteZero_Transaction | Boolean | `false` |
| `write_deferrable` | WriteDeferrable_Transaction | Boolean | `false` |
| `write_no_snoop_full` | WriteNoSnoopFull_Transaction | Boolean | `false` |
| `invalidate_hint` | InvalidateHint_Transaction | Boolean | `false` |
| `deallocation` | DeAllocation_Transactions | Boolean | `false` |
| `shareable_cache` | Shareable_Cache_Support | Boolean | `false` |
| `dvm` | DVM_Message_Support, DVM_v8, DVM_v8.1, DVM_v8.4, DVM_v9.2 | `none`, `receiver` | `none` |
| `coherency_connection` | Coherency_Connection_Signals | Boolean | `false` |
| `flow_control` | AXI_Transport, Credit_Control, Num_RP_AR, Num_RP_AWW, Shared_Credits_AR, Shared_Credits_AW, Shared_Credits_W | `ready`, `credited` | `ready` |
| `act` | ACT_Support, ACT_R_WIDTH, ACT_W_WIDTH | Boolean | `false` |

## Request attributes

The request attributes go with each packet of a request. They keep their values
through width conversion, packet splitting, pipes and clock domain crossings.

| Field | Initiator ports | Target ports | Value at the target |
| --- | --- | --- | --- |
| `mpam` | AWMPAM and ARMPAM, 11 bits for `partid_9` and 14 bits for `partid_12` | The same | MPAM_NS, PARTID and PMG of the request. A 9-bit PARTID gets zeros above it in a 14-bit port |
| `subsystem_id_width` | AWSUBSYSID and ARSUBSYSID | The same | The subsystem ID of the request, with zeros above it |
| `subsystem_id` | None. The value of every request of the initiator | Not allowed | |
| `nsaid` | AWNSAID and ARNSAID, 4 bits | The same | The NSAID of a Non-secure request, 0 for other requests. See below |
| `pbha` | AWPBHA and ARPBHA, 4 bits | The same | The PBHA of the request |
| `prot: false` | No AWPROT and ARPROT | No AWPROT and ARPROT | |
| `priv_inst` | AWPRIV, AWINST, ARPRIV and ARINST | The same | AxPRIV is protection bit 0 and AxINST is bit 2 after the `attributes` mapping |
| `pas_width: 1` | AWPAS and ARPAS, 1 bit | The same | AxPAS is protection bit 1 after the `attributes` mapping |
| `cache: false` | No AWCACHE and ARCACHE | No AWCACHE and ARCACHE | |

The table gives the target values when the initiator has no attribute port.

| Initiator | NSAID, PBHA, subsystem ID | MPAM | Protection | AxCACHE |
| --- | --- | --- | --- | --- |
| Without the port | 0, or the `subsystem_id` value | MPAM_NS is AxPROT[1]. PARTID and PMG are 0 | `prot: false` without AxPRIV, AxINST or AxPAS gives 0 for those bits | 0 with `cache: false` |
| APB, AHB, Wishbone, TileLink, AXI4, AXI3, AXI4-Lite | 0 | MPAM_NS is AxPROT[1]. PARTID and PMG are 0 | Its protection | Its AxCACHE |

A target sees a Non-secure request when its AxPROT[1] or AxPAS is 1, after
the `attributes` mapping. Its AWNSAID and ARNSAID are 0 for every other
request, because Issue L, A10.1.1, allows NSAID only in the Non-secure address
space. A target without AxPROT and AxPAS sees no Non-secure request, so its
NSAID is always 0. MPAM_NS keeps the value of the request also when the mapping
changes AxPROT[1]. AMBA permits all four combinations of MPAM_NS and the
security of a request (CHI Issue E.b, 11.3.1).

Each target port must hold the attributes of every initiator that reaches it.
A subsystem ID port narrower than the subsystem ID of such an initiator, or a
`partid_9` port that a `partid_12` initiator reaches, gives
`NCL_AXI5_PROPERTIES`. `subsystem_id` needs `subsystem_id_width: 0` on an
initiator. An `attributes` mapping of a signal that the target omits gives
`NCL_TARGET_ATTRIBUTES`.

## Data side

[Data user bits, poison and memory tags](axi5-data.md) describes WUSER, RUSER,
poison bits and tag granule groups.

AXI5 and ACE5-Lite endpoints with poison or trace ports are 32, 64 or 128 bits
wide, as are AXI5 data user ports (other widths give `NCL_AXI5_DATA_WIDTH`).
ACE5-Lite has no data user ports. Endpoints with [memory tagging](axi5-mte.md)
are 64, 128 or 256 bits wide (`NCL_AXI5_TAGS` below 64, `NCL_AXI5_DATA_WIDTH`
above 256).

## Trace

`trace: true` gives AWTRACE, WTRACE, BTRACE, ARTRACE and RTRACE (Issue L,
A12.3). The network carries the trace bits when some initiator and some target
have the ports.

| Signal | Rule |
| --- | --- |
| AWTRACE, ARTRACE | The request's bit goes with each packet. A target gets 0 from an initiator without the port |
| WTRACE | Each strobed byte carries the bit of its write transfer. A target gets the OR of the strobed bytes of its transfer, so a transfer without a strobed byte has WTRACE 0 |
| RTRACE at a target | Each byte of the read transfer carries the bit |
| RTRACE at an initiator | ARTRACE of the request OR the bits of the bytes of the read word. A transfer with SLVERR, DECERR or TRANSFAULT has only the request's bit |
| BTRACE at a target | The bit goes back with the write response |
| BTRACE at an initiator | AWTRACE of the request OR the BTRACE of each packet of a split write |

A response from a target without a trace port keeps the request's trace bit.
Every response that the network gives itself also keeps that bit. These rules
follow Issue L. A target without the ports does not see the trace bits.

## Response echoes

`unique_id` and the loop widths give an initiator values that come back with
the response of each request. The initiator stores them with the request and
returns them itself. The values do not travel to the target.

| Field | Initiator ports | Returned value |
| --- | --- | --- |
| `unique_id` | AWIDUNQ, ARIDUNQ, BIDUNQ and RIDUNQ | BIDUNQ is the AWIDUNQ of the write. RIDUNQ is the ARIDUNQ of the read, on every read transfer |
| `write_loop_width` | AWLOOP and BLOOP | BLOOP is the AWLOOP of the write |
| `read_loop_width` | ARLOOP and RLOOP | RLOOP is the ARLOOP of the read, on every read transfer |

The values return with every response, including a target response and a
local response for a decode miss or a refused burst. For a split request, the
values return in the single B response or R stream.

Each request in flight keeps its own values. Several requests can be in flight.
Their responses can return in any order that the AXI ordering rules allow.

An `axi5` target with these fields has the same ports. The network drives
AWLOOP and ARLOOP zero and does not read BIDUNQ, RIDUNQ, BLOOP and RLOOP.
AWIDUNQ and ARIDUNQ are 1 for tagged requests at a tag-capable target and 0
otherwise. The network does not use AWIDUNQ and ARIDUNQ for ordering.

## Target AxREGION and AxQOS

`axi4`, `axi5` and `ace5_lite` targets can drive AxREGION and AxQOS. The network
computes both values at the target, so they need no initiator port.

| Field | Place | Values | Result |
| --- | --- | --- | --- |
| `region_port` | Target | Boolean, default `false` | AWREGION and ARREGION ports of 4 bits |
| `region` | Each mapping of a target | 0 to 15, default 0 | The AxREGION of each request that the mapping decodes |
| `axqos_levels` | Target | 8 values from 0 to 15 that never decrease. Empty by default | AWQOS and ARQOS ports. Value L is the AxQOS of a request at scheduling level L |

Two mappings with different global windows can reach one local window. Their
regions tell the requests apart. A packet never crosses a mapping, so each
packet of a split request has the region of its own address.

The level of a request is its [scheduling level](scheduling.md) at the target.
It comes from a fixed level, an AxQOS map or a bandwidth marker. In a network
without scheduling levels, each request uses level 0 and drives
`axqos_levels[0]`.

A nonzero `region` without `region_port`, a region above 15 and
`region_port` on another protocol give `NCL_TARGET_REGION`. An initiator has no
AxREGION port, and `region_port` on an initiator gives `NCL_TARGET_REGION`.
`axqos_levels` that is not 8 values of 0 to 15 that never decrease gives
`NCL_QOS_MAP`.

## Constraints

Some properties are rules about the transactions. The validator checks them.

| Field | At an initiator | At a target |
| --- | --- | --- |
| `consistent_decerr` | The initiator returns DECERR on all read transfers of a 64-byte cache line or on none. Each target that it reaches must declare `consistent_decerr: true` or be a target whose errors the initiator receives as SLVERR. Each mapping must be at least 64 bytes. `slverr_only: true` also meets the property | The target declares that its subordinate meets the property |
| `device_normal_independence` | A declaration. The network keeps the order of one ID | Each initiator that reaches the target must declare `true` |
| `max_transaction_bytes` | A declaration: every transaction of the initiator is at most this size and does not cross a block of this size. See the FIXED burst rule below | Each packet to the target is at most this size and stays inside one block of this size |
| `regular_only`, `wrap_line_only`, `no_fixed_bursts` | A declaration | Only `false`. Packet splitting and burst merging change the shape of a burst, and an AXI target receives FIXED bursts |

Issue L, A3.1.3, counts Size x Length for every transaction, including FIXED
bursts. An AXI5 or ACE5-Lite target's `max_transaction_bytes` bounds its INCR
and WRAP packets. FIXED and exclusive bursts stay whole. An exclusive burst
above the limit returns an error without target access.

For each initiator that can send FIXED bursts to the target, the limit must
fit 16 transfers of the initiator's data width. A shorter `len_width` reduces
that count. An AXI5 or ACE5-Lite initiator can also declare
`max_transaction_bytes` no larger than the target's limit.
The limit must hold one data word of the target and of each initiator that
reaches it. Other definitions give `NCL_AXI5_PROPERTIES`.

APB, AHB, Wishbone and TileLink targets give SLVERR for their errors. AXI4,
AXI3 and AXI4-Lite targets can give DECERR. See
[error responses](address-map.md#error-responses).

The [AXI5 property table](axi5-properties.md) gives the class of each property of
the specification.
