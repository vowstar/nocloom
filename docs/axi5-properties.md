# AXI5 property table

The AMBA AXI Protocol Specification, IHI 0022 Issue L, lists 97 interface
properties in its property matrix (table B2.4). This page gives the class of
each property and the reason. [AXI5 interfaces](axi5.md) describes the fields
of the `axi5` object.

| Class | Meaning |
| --- | --- |
| Pass through | The network does not use the value. It carries the value from end to end by a fixed rule |
| Interpreted | The network uses the property, generates its value, or checks it as a constraint |
| Rejected | The network refuses a definition that enables the property |

A property passes through only when it has a fixed rule for width conversion,
packet splitting and clock domain crossings.

## Pass-through properties

| Property | Reason |
| --- | --- |
| USER_REQ_WIDTH | Each AWUSER or ARUSER bit can drive a named request flag. Each packet of a request carries the flags. See [user signals](user-signals.md) |
| USER_RESP_WIDTH | BUSER and RUSER use the response user field. A write that the network splits returns the BUSER of its last packet |
| MPAM_Support | AWMPAM and ARMPAM go with each packet of the request |
| MPAM_WIDTH | The width follows `mpam`. It is 11 bits for a 9-bit PARTID and 14 bits for a 12-bit PARTID |
| SUBSYSID_WIDTH | AWSUBSYSID and ARSUBSYSID go with each packet. A target port must hold the widest value that reaches it |
| PBHA_Support | AWPBHA and ARPBHA go with each packet of the request |
| USER_DATA_WIDTH | `data_user_width` gives WUSER and the data part of RUSER. Each data byte carries its own group of user bits. See [data side](axi5.md#data-side) |
| Poison | `poison` gives WPOISON and RPOISON. The port has one bit per eight data bytes, with at least one bit. Each selected byte uses its granule's bit. See [data side](axi5.md#data-side) |
| Trace_Signals | `trace` gives the five trace signals. AWTRACE and ARTRACE go with each packet. WTRACE and RTRACE follow the data bytes. BTRACE and RTRACE at an initiator include the trace bit of the request. See [trace](axi5.md#trace) |
| SECSID_WIDTH | 1 bit when `untranslated` is set. AxMMUSECSID goes with each packet. Width 2 needs RME, which is rejected |
| SID_WIDTH | `sid_width` sets AxMMUSID width, 0 to 32 bits. AxMMUSID goes with each packet |
| SSID_WIDTH | `ssid_width` sets AxMMUSSID width, 0 to 20 bits, with AxMMUSSIDV when nonzero. Both go with each packet |

## Interpreted properties

| Property | Reason |
| --- | --- |
| ADDR_WIDTH | The network decodes the address. `address_width` sets the port width |
| DATA_WIDTH | `data_width` sets the port width from 32 to 1024 bits. The network converts between widths |
| ID_W_WIDTH | `id_width` sets one width for the write and read ID ports. The network uses the ID to order responses |
| ID_R_WIDTH | `id_width` sets one width for the write and read ID ports |
| LEN_Present | An initiator with `len_width: 0` has no AxLEN port. A target always has AxLEN, because the network sends bursts |
| SIZE_Present | AxSIZE is always present. The network converts transfer sizes between data widths |
| BURST_Present | AxBURST is always present. The network splits and merges bursts |
| WSTRB_Present | WSTRB is always present. The network uses the strobes to select bytes |
| WLAST_Present | WLAST is always present. An initiator checks it against the burst length |
| RLAST_Present | RLAST is always present. The network uses it to find the end of a read |
| BRESP_WIDTH | 2 bits by default, 3 bits when `untranslated` is `v2` through `v4` or `write_deferrable` is enabled |
| RRESP_WIDTH | 2 bits by default, 3 bits when `untranslated` is `v2` through `v4`, `prefetch` or `shareable_cache` is enabled |
| Check_Type | [Interface checks](axi5-interface-checks.md) generate and check odd parity at each enabled port |
| NSAccess_Identifiers | The target drives the request NSAID only for a Non-secure access after protection mapping. Other accesses drive zero. See [request attributes](axi5.md#request-attributes) |
| PROT_Present | `prot` selects the AxPROT ports. The three protection bits go with each packet |
| INSTPRIV_Present | `priv_inst` selects the AxPRIV and AxINST ports. They map to protection bits 0 and 2 |
| PAS_WIDTH | `pas_width` is 0 or 1. AxPAS bit 0 maps to protection bit 1. Wider values need RME or GDI, which are rejected |
| CACHE_Present | `cache` selects the AxCACHE ports. An initiator without them sends `0000` |
| QOS_Present | An initiator maps AxQOS to a scheduling level with `qos.axqos_map`. A target drives AxQOS from the level of the request with `axqos_levels` |
| REGION_Present | A target drives AxREGION from the address map window that the request hits. An initiator has no AxREGION port |
| Exclusive_Accesses | The target field `exclusive` selects how the network serves exclusive accesses |
| Consistent_DECERR | The validator checks each target that an initiator with `consistent_decerr: true` reaches |
| Max_Transaction_Bytes | An initiator's value is a declaration. A target's value bounds each packet to it, and each initiator that reaches it must send no larger FIXED burst |
| Regular_Transactions_Only | An initiator can have any value. A target must have `false`, because packet splitting changes the shape of a burst |
| Wrap_CLS_Modifiable | An initiator can have any value. A target must have `false`, because the network does not limit WRAP bursts to cache lines |
| Fixed_Burst_Disable | An initiator can have any value. A target must have `false`, because an AXI target receives FIXED bursts |
| Unique_ID_Support | An initiator stores AWIDUNQ and ARIDUNQ and returns them on BIDUNQ and RIDUNQ. A target drives AWIDUNQ and ARIDUNQ high on tagged requests and AWIDUNQ high on unique-ID ACE5-Lite opcodes, and zero otherwise. See [response echoes](axi5.md#response-echoes) |
| Loopback_Signals | An initiator stores AWLOOP and ARLOOP and returns them on BLOOP and RLOOP. A target sees AWLOOP and ARLOOP zero |
| LOOP_W_WIDTH | `write_loop_width` sets the width of AWLOOP and BLOOP, 0 to 8 bits |
| LOOP_R_WIDTH | `read_loop_width` sets the width of ARLOOP and RLOOP, 0 to 8 bits |
| Device_Normal_Independence | The network keeps the order of one ID. A target with `true` needs the same value at each initiator that reaches it |
| Ordered_Write_Observation | The property has no field. An initiator port of the network does not give this guarantee |
| Multi_Copy_Atomicity | The property has no field. The network has no cache, and each address reaches one target |
| Read_Interleaving_Disabled | The property has no field in the `axi5` object. A target sets `read_interleaving_disabled`. An initiator port can interleave the read data of different IDs |
| Shareable_Transactions | `shareable` selects the AxDOMAIN ports. AxDOMAIN goes with each packet. An initiator admits only the transactions of the [legal set](ace5-lite.md#legal-transactions) |
| AWSNOOP_WIDTH | 0, 4 or 5. The network carries WriteUniqueFull and the enabled extended write opcodes, and gives unlisted opcodes SLVERR |
| ARSNOOP_WIDTH | 0 or 4. The network admits `0000`, enabled [read cache maintenance](ace5-lite.md#read-cache-maintenance), [deallocating reads](ace5-lite-opcodes.md#writenosnoopfull-and-deallocating-reads) and [shareable cache reads](ace5-lite-opcodes.md#shareable-cache) |
| Cache_Line_Size | Only 64 bytes. The network checks WriteUniqueFull and read cache maintenance against this size |
| CMO_On_Read | `cmo_on_read` enables CleanShared, CleanInvalid and MakeInvalid. The network checks the shape of each request, selects the target and sends it a whole-line INCR request. See [read cache maintenance](ace5-lite.md#read-cache-maintenance) |
| Untranslated_Transactions | `untranslated` selects `v1`, `v2`, `v3` or `v4`. Initiators with `translation_target` route untranslated requests directly with full addresses. `v1` and `v2` initiators without `translation_target` decode through MMU target windows. See [untranslated transactions](axi5-untranslated.md) |
| MMUFLOW_Present | `mmu_flow` gives AxMMUATST on `v1` and AxMMUFLOW on `v2` through `v4`. The network maps `v1` AxMMUATST to Stall or ATST, rejects `v2` flows to `v1`, and gates target TRANSFAULT on PRI (`11`) |
| MTE_Support | `mte` selects `basic`, `simplified` or `standard`. The network carries tag operations and 16-byte granule groups, merges two-part target write responses and emits combined responses at `standard` initiators. See [memory tagging](axi5-mte.md) |
| Atomic_Transactions | Initiator `axi5.atomic` admits AWATOP requests. Target `atomic` selects `none` (local SLVERR), `target` (native AWATOP) or `network` (adapter read-modify-write for Normal memory) |
| CMO_On_Write | `cmo_on_write` enables dataless write cache maintenance operations on AW. See [extended opcodes](ace5-lite-opcodes.md#write-cache-maintenance) |
| AWCMO_WIDTH | 2 bits when `cmo_on_write` is enabled, selecting the maintenance operation on AW |
| Write_Plus_CMO | `write_plus_cmo` enables WritePtlCMO and WriteFullCMO with `AWCMO`. A split WriteFullCMO becomes WritePtlCMO |
| Persist_CMO | `persist_cmo` enables persistent CMOs on AW with `cmo_on_write` (using `BCOMP` and `BPERSIST`) and AR CleanSharedPersist with `cmo_on_read`. See [persistent cache maintenance](ace5-lite-opcodes.md#persistent-cache-maintenance) |
| Cache_Stash_Transactions | `cache_stash` selects `basic` or `full`, carrying WriteUniquePtlStash, WriteUniqueFullStash, StashOnceShared and StashOnceUnique with target conversions. See [cache stashing](ace5-lite-opcodes.md#cache-stashing) |
| STASHNID_Present | `stash_nid` adds AWSTASHNID and AWSTASHNIDEN with `cache_stash: full` |
| STASHLPID_Present | `stash_lpid` adds AWSTASHLPID and AWSTASHLPIDEN with `cache_stash: full` |
| Prefetch_Transaction | `prefetch` enables dataless Prefetch on AW and 3-bit RRESP PREFETCHED, with local OKAY at non-supporting targets |
| WriteZero_Transaction | `write_zero` enables dataless WriteZero on AW and expands it to a 64-byte zero write for targets without `write_zero` |
| InvalidateHint_Transaction | `invalidate_hint` enables 5-bit AWSNOOP InvalidateHint, with local OKAY at non-supporting targets |
| WriteNoSnoopFull_Transaction | `write_no_snoop_full` carries WriteNoSnoopFull in NSH and SYS and downgrades to WriteNoSnoop at non-supporting targets or after a cut |
| DeAllocation_Transactions | `deallocation` carries ReadOnceCleanInvalid and ReadOnceMakeInvalid in SH and downgrades to ReadOnce at non-supporting targets |
| WriteDeferrable_Transaction | `write_deferrable` carries 5-bit AWSNOOP WriteDeferrable with 3-bit BRESP DEFER and UNSUPPORTED, answering UNSUPPORTED locally when unsupported or cut |
| UnstashTranslation_Transaction | `unstash_translation` carries dataless 5-bit AWSNOOP UnstashTranslation hints to the translation target or MMU window, or answers OKAY locally |
| Shareable_Cache_Support | `shareable_cache` carries ReadShared, ReadClean, WriteBackFull, WriteEvictFull, WriteNoSnoopFull and 3-bit RRESP OKAYDIRTY. See [shareable cache](ace5-lite-opcodes.md#shareable-cache) |

## Rejected properties

| Property | Reason |
| --- | --- |
| Wakeup_Signals | The network has no clock or power control that uses AWAKEUP |
| QoS_Accept | The network has no function that uses VAWQOSACCEPT or VARQOSACCEPT |
| Busy_Support | The network has no rule to combine the BBUSY and RBUSY values of split packets |
| Read_Data_Chunking | Width conversion uses the order of the read transfers. Chunks can arrive in a different order |
| RCHUNKNUM_WIDTH | The property follows Read_Data_Chunking |
| RCHUNKSTRB_WIDTH | The property follows Read_Data_Chunking |
| RME_Support | The request names more address spaces than the three protection bits hold |
| GDI_Support | The property needs the 3-bit AxPAS codes |
| MEC_Support | The network has no field for AxMECID |
| MECID_WIDTH | The property follows MEC_Support |
| Storage_CMO | The property adds a cache maintenance operation to the point of physical storage |
| DVM_Message_Support | The messages use the AC and CR channels. The network has no such channels |
| DVM_v8 | The property follows DVM_Message_Support |
| DVM_v8.1 | The property follows DVM_Message_Support |
| DVM_v8.4 | The property follows DVM_Message_Support |
| DVM_v9.2 | The property follows DVM_Message_Support |
| Coherency_Connection_Signals | The signals control the delivery of DVM messages |
| AXI_Transport | The network ports use VALID and READY flow control |
| Credit_Control | The property follows AXI_Transport |
| Num_RP_AR | The property follows AXI_Transport |
| Num_RP_AWW | The property follows AXI_Transport |
| Shared_Credits_AR | The property follows AXI_Transport |
| Shared_Credits_AW | The property follows AXI_Transport |
| Shared_Credits_W | The property follows AXI_Transport |
| ACT_Support | The network does not carry the AxACT values |
| ACT_R_WIDTH | The property follows ACT_Support |
| ACT_W_WIDTH | The property follows ACT_Support |

## Interface classes

| Protocol value | Result |
| --- | --- |
| `axi5` | Accepted |
| `ace5_lite` | Accepted. See [ACE5-Lite interfaces](ace5-lite.md) |
| `axi5_lite` | Refused with `NCL_UNSUPPORTED_PROTOCOL` |
| `ace5_lite_dvm` | Refused with `NCL_UNSUPPORTED_PROTOCOL` |
| `ace5_lite_acp` | Refused with `NCL_UNSUPPORTED_PROTOCOL` |
| `ace5`, `ace`, `ace_lite` | Refused with `NCL_UNSUPPORTED_PROTOCOL`. Issue L does not describe these classes |

Issue L has no barrier transactions. No interface has AxBAR ports.
