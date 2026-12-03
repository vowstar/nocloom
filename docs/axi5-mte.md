# AXI5 memory tagging

AXI5 and ACE5-Lite endpoints support the Memory Tagging Extension (IHI 0022
Issue L, section A12.2) through `axi5.mte`. Setting `mte` to `basic`,
`simplified` or `standard` adds tag operation and tag data ports. With the
default `none`, an endpoint generates no tag ports.

```yaml
initiators:
  - name: cpu
    clock_domain: main
    protocol: axi5
    data_width: 128
    id_width: 4
    len_width: 8
    axi5: {mte: standard}
targets:
  - name: ram
    clock_domain: main
    protocol: axi5
    data_width: 64
    id_width: 6
    len_width: 8
    attributes: amba
    mappings: [{base: "0x0", size: "0x10000"}]
    axi5: {mte: standard}
```

## Levels and signals

`axi5.mte` accepts `none`, `basic`, `simplified` or `standard` (default `none`).
Any other value gives `NCL_AXI5_PROPERTIES`.

| Level | Initiator and target ports | Read AxTAGOP | Write AxTAGOP |
| --- | --- | --- | --- |
| `none` | None | None | None |
| `basic` | AWTAGOP, ARTAGOP, WTAG, WTAGUPDATE, RTAG | Invalid, Transfer | Invalid, Transfer, Update |
| `simplified` | Same as `basic` | Invalid, Transfer, Fetch | Invalid, Transfer, Update |
| `standard` | Same plus BTAGMATCH and BCOMP | Invalid, Transfer, Fetch | Invalid, Transfer, Update, Match |

WTAG and RTAG have 4 bits for each 16 bytes of data, at least 4 bits.
WTAGUPDATE has 1 bit for each tag nibble. A 64-bit or 128-bit port has 4-bit
WTAG and RTAG and 1-bit WTAGUPDATE. A 256-bit port has 8-bit WTAG and RTAG and
2-bit WTAGUPDATE.

## Tag operations by opcode

Invalid can be used on every supported opcode. Tables A12.11 and A12.13 of
IHI 0022 Issue L give the other combinations. Each request also needs the
cache attributes, domain and shape required for its opcode.

| Read opcode | Basic | Simplified | Standard |
| --- | --- | --- | --- |
| ReadNoSnoop | Transfer | Transfer, Fetch | Transfer, Fetch |
| ReadOnce | Transfer | Transfer | Transfer |
| ReadShared, ReadClean | Transfer | Transfer | Transfer |
| ReadOnceCleanInvalid, ReadOnceMakeInvalid | Invalid only | Invalid only | Invalid only |
| CleanShared, CleanSharedPersist, CleanInvalid, MakeInvalid | Invalid only | Invalid only | Invalid only |

| Write opcode | Basic | Simplified | Standard |
| --- | --- | --- | --- |
| WriteNoSnoop | Update | Update | Transfer, Update, Match |
| WriteUniquePtl, WriteUniqueFull | Update | Update | Update |
| WriteNoSnoopFull | Update | Transfer, Update | Transfer, Update, Match |
| WriteBackFull | Update | Transfer, Update | Transfer, Update |
| WriteEvictFull | Transfer | Transfer | Transfer |
| WritePtlCMO, WriteFullCMO | Invalid only | Transfer, Update | Transfer, Update |
| Prefetch | Invalid only | Transfer | Transfer |
| CMO, WriteZero, WriteDeferrable, InvalidateHint | Invalid only | Invalid only | Invalid only |
| WriteUniquePtlStash, WriteUniqueFullStash, StashOnceShared, StashOnceUnique | Invalid only | Invalid only | Invalid only |
| StashTranslation, UnstashTranslation | Invalid only | Invalid only | Invalid only |

Transfer on `WritePtlCMO` and `WriteFullCMO` requires the Non-shareable
domain. Match requires `AWLOCK` low. Atomic transactions cannot share a
network with memory tagging.

Prefetch Transfer asks the target to prefetch tags if it can. It uses AW and
B with no W transfers. See Issue L A8.6 and A12.2.9 and the
[Prefetch rules](ace5-lite-opcodes.md#prefetch-writezero-and-invalidatehint).
If `WriteBackFull` becomes `WriteUniqueFull` or `WriteUniquePtl`, the
network drops the clean tags of Transfer. The same applies to a Simplified
`WriteNoSnoopFull` that becomes `WriteNoSnoop`. Update keeps dirty tags.

## Endpoint compatibility

Connected tag-capable endpoints must satisfy Issue L, table A12.8. A target of a
lower level than a reaching initiator gives `NCL_AXI5_TAGS`.

| Initiator `mte` | Tag-capable targets allowed |
| --- | --- |
| `none` | `basic`, `simplified`, `standard` |
| `basic` | `basic`, `simplified`, `standard` |
| `simplified` | `simplified`, `standard` |
| `standard` | `standard` |

An initiator with `mte` can also connect to any target without tags, including
an `axi5` or `ace5_lite` target with `mte: none` and any other target protocol.
For those targets the network acts as a location without tag support (Issue L,
A12.2.7).

| Request to a target without tags | Network action |
| --- | --- |
| Data write Transfer or Update | Writes data normally and drops tags. Returns the target BRESP |
| Prefetch Transfer | Sends Prefetch on AW if the target supports it. Otherwise answers OKAY locally |
| Write Match | Writes data normally. Returns combined B with BTAGMATCH Fail (`2'b10`) |
| Read Transfer or Fetch | Reads data normally. Returns RTAG zero |

## Combined write response

At a `standard` target port, the network accepts one combined B transfer or
two separate B transfers from the external target.
Separate transfers carry Completion (BCOMP 1, BTAGMATCH Separate `2'b01`) and
Match (BCOMP 0, BTAGMATCH Pass `2'b11` or Fail `2'b10`) in either order, with
other responses between them. The network keeps the port's write context until
both parts arrive, then sends one write response packet. Both transfers
contribute to BRESP. DECERR takes priority over SLVERR, which takes priority
over OKAY. BTAGMATCH carries the comparison result independently.

Completion and combined transfers keep write order. A separate Match keeps no
order. The network can delay AW for a Match write at the target port.
It waits for the Match of each older Match write with the same target ID.
Each separate Match then belongs to the one Match write of its target ID
that waits for it.

At a `standard` initiator, the network always returns one combined B transfer
with BCOMP 1. For a Match write, BTAGMATCH is Pass (`2'b11`) only when every
packet of the write passes, and Fail (`2'b10`) otherwise. For non-Match writes,
BTAGMATCH is None (`2'b00`).

## Tag rules and limits

Endpoints with `mte` support 64, 128 and 256 data bits across all nine width
pairs on 32-bit and 64-bit networks. See [AXI5 data side](axi5-data.md#memory-tags)
for how granule groups move through width conversion and narrow write merging.

| Rule | Behavior or diagnostic |
| --- | --- |
| Endpoint width below 64 bits | Rejected with `NCL_AXI5_TAGS` (Issue L, A12.2.1) |
| Endpoint width 512 or 1024 bits | Rejected with `NCL_AXI5_DATA_WIDTH` |
| `cache: false` with `mte` | Rejected with `NCL_AXI5_TAGS` (Issue L, A12.2.4) |
| `untranslated: v1` or `v2` with `mte` | Rejected with `NCL_AXI5_TAGS` (Issue L, A12.2.1). `none`, `v3` and `v4` are accepted |
| `cache_line_bytes` other than 64 | Rejected with `NCL_AXI5_UNSUPPORTED` |
| Tag-capable target `id_policy: folded`, or `automatic` resolving to folded | Rejected with `NCL_TARGET_ID_POLICY`. Widen `id_width` or use `id_policy: pooled` |
| Pair with a tag-capable target having `max_bytes`, `boundary_bytes` or a reachable window below 64 bytes | Rejected with `NCL_AXI5_TAGS`. Tagged requests to tag-capable targets are never split |
| Packet splitting to a target without tags | Allowed. Tags are dropped and Match returns Fail |

An initiator answers these illegal tag combinations locally with SLVERR,
BTAGMATCH Fail for Match writes, and zero RTAG for reads, without accessing any
target.

| Local SLVERR condition | Specification section |
| --- | --- |
| Tag data request with AxMMUVALID high | Issue L, A12.2.1 and A12.2.4 |
| Tag data request with FIXED burst | Issue L, A12.2.4 |
| Tag data request with AxCACHE outside Normal Write-Back (AxCACHE[3:2] zero or AxCACHE[1:0] different from `2'b11`) | Issue L, A12.2.4 |
| Tag data request larger than 64 bytes or crossing a 64-byte cache line boundary | Issue L, A12.2.4 |
| Reserved ARTAGOP (`2'b10`) | Issue L, Table A12.10 |
| Read Fetch not cache-line-sized (64 bytes) and Regular | Issue L, Table A12.10 and A3.1.8 |
| A tag operation outside the table for its opcode, domain and MTE level | Issue L, Tables A12.11 and A12.13 |

The network does not check the rules below, so the manager must satisfy them.

| Manager responsibility | Reason not checked by the network | Specification section |
| --- | --- | --- |
| Keep AxID unique in flight for tagged requests. Drive AxIDUNQ high when present | The initiator ID table tracks per-ID target order, not tag uniqueness. The target adapter drives target AxIDUNQ from the tag operation | Issue L, A12.2.4 |
| Keep WTAG and WTAGUPDATE consistent across transfers of one tag. Clear WTAGUPDATE outside Update and on partial granules. Drive WTAG zero on Invalid | The initiator admits requests on AW and streams W transfers without buffering the burst | Issue L, A12.2.4, A12.2.6 and Table A12.12 |
| Assert all container WTAGUPDATE bits on `simplified` Update writes | The initiator streams W transfers without checking per-beat WTAGUPDATE masks | Issue L, Table A12.7 and Table A12.13 |

## Interactions

| Feature | Behavior |
| --- | --- |
| `unique_id: true` | A tag-capable target drives AxIDUNQ high for tagged requests. Prefetch and [other extended opcodes](ace5-lite-opcodes.md) can require AWIDUNQ high with Invalid. Initiator BIDUNQ and RIDUNQ echo the request value |
| Decode miss | When answered, returns DECERR, or SLVERR with `slverr_only: true`. Match writes return BTAGMATCH Fail and reads return zero RTAG |
| Target timeout, `on_expiry: error` | Returns SLVERR with BTAGMATCH Fail for Match writes and zero RTAG for reads |
| Error log | Target logs observe 32-bit targets only ([error logging](error-logging.md#supported-networks)) and do not observe tag-capable targets. Link parity logs work on 32-bit networks with tag-capable endpoints |
| Interface checks | `interface_check: all` adds AxCTLCHK3 for AxTAGOP, WTAGCHK, RTAGCHK, and covers BCOMP and BTAGMATCH in BRESPCHK. See [interface checks](axi5-interface-checks.md) |
| ACE5-Lite and separate paths | Supported on `ace5_lite` endpoints and in networks with [separate read and write paths](read-write-paths.md) |
