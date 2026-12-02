# ACE5-Lite extended opcodes

This page describes the optional ACE5-Lite request opcodes configured in the
`axi5` object of `ace5_lite` and `axi5` endpoints. See
[ACE5-Lite interfaces](ace5-lite.md) for the base shareable ports and
[AXI5 interfaces](axi5.md) for the full field list.

The initiator checks the address channel fields of each opcode before target
access. A request that fails these checks returns SLVERR. See
[MTE tag operations](axi5-mte.md#tag-operations-by-opcode) for the tag checks.

Invalid opcode property combinations give `NCL_ACE5_LITE_OPCODES`.

## Write cache maintenance

Set `cmo_on_write: true` to admit dataless write cache maintenance operations
(CMOs, `AWSNOOP` `0110`, one Regular 64-byte line) and add the 2-bit `AWCMO`
port (`00` CleanInvalid, `01` CleanShared). Each enabled endpoint requires an
`AWSNOOP` port, `AWCACHE`, a write channel and enough `AWLEN` bits for a
64-byte line. Set `write_plus_cmo: true` with `cmo_on_write: true` to admit
`WritePtlCMO` (`1010`, within one 64-byte line, not FIXED) and `WriteFullCMO`
(`1011`, one Regular 64-byte line). All three opcodes require Normal memory
(`AWCACHE[1]` high), NSH or SH domain, and `AWLOCK` low. Non-CMO write opcodes
must keep `AWCMO` at `00`. Nonzero `AWCMO` on any other write returns SLVERR
locally with no target access.

A dataless write CMO takes no W transfers and arrives at a supporting target as
one 64-byte line INCR on AW with no W beats. A `WriteFullCMO` split by a
[packet limit](packets.md#bounded-packets) becomes `WritePtlCMO` at the target.
SH operations need a target with `shareable: true`, and dataless CMOs and
`WriteFullCMO` need the 64-byte line to fit one mapping. Non-shareable targets
enabling `cmo_on_write` require the AMBA `AWCACHE` mapping
(`NCL_TARGET_ATTRIBUTES`). A dataless write CMO, `WritePtlCMO` or
`WriteFullCMO` sent to a target without the field returns SLVERR locally with
no target access.

On a tag-capable initiator, a dataless write CMO needs `AWTAGOP` Invalid.
`WritePtlCMO` and `WriteFullCMO` reject Match.

## Persistent cache maintenance

Set `persist_cmo: true` with `cmo_on_write: true` to admit `AWCMO` `10`
(CleanSharedPersist) and `11` (CleanSharedDeepPersist). That adds `BCOMP` and
`BPERSIST`. Target ports merge separate Completion and Persist beats in any
legal order and keep errors from either part. Multiple persistent and ordinary
writes can share one ID.

A separate Persist keeps no order. The network can delay AW for a persistent
write CMO at the target port. It waits for Persist from each older persistent
write CMO with the same target ID. The network returns one combined B per
persistent write CMO to the initiator, with `BCOMP` and `BPERSIST` high.
Targets with `persist_cmo: true` reject `id_policy: folded` (or `automatic`
resolving to folded) with `NCL_TARGET_ID_POLICY`.

With `cmo_on_read: true`, `persist_cmo: true` also admits `ARSNOOP` `1010`
(CleanSharedPersist) on AR to targets that declare both `cmo_on_read: true` and
`persist_cmo: true`.

## Cache stashing

Set `cache_stash` to `basic` or `full` to admit the four cache stash opcodes.
Both levels require `shareable: true`, an `AWSNOOP` port, `AWCACHE`, a write
channel and enough `AWLEN` bits for a 64-byte line. Set `stash_nid: true` or
`stash_lpid: true` only with `cache_stash: full` to add the 11-bit `AWSTASHNID`
and `AWSTASHNIDEN`, or the 5-bit `AWSTASHLPID` and `AWSTASHLPIDEN` ports.

| Transaction | AWSNOOP | Domain | Shape | At another target |
| --- | --- | --- | --- | --- |
| WriteUniquePtlStash | `1000` | SH | Inside one 64-byte line, not FIXED, Normal | Becomes WriteUniquePtl (or plain write without AWSNOOP) |
| WriteUniqueFullStash | `1001` | SH | One Regular 64-byte line, Normal | Becomes WriteUniqueFull, or WriteUniquePtl after a cut |
| StashOnceShared | `1100` | NSH, SH | One Regular 64-byte line, Normal, no W | Local OKAY, no target access |
| StashOnceUnique | `1101` | NSH, SH | One Regular 64-byte line, Normal, no W | Local OKAY, no target access |

All four require `AWLOCK` low. A `WriteUniqueFullStash` split by a packet limit
becomes `WriteUniquePtlStash` at a supporting target. Dataless `StashOnce`
requests arrive as one 64-byte line INCR on AW with no W beats.

Stash target enables follow IHI 0022 Issue L A8.7.4. `AWSTASHNIDEN` and
`AWSTASHLPIDEN` must stay low on non-stash opcodes. On stash opcodes, any
combination of the two enables is legal and forwarded independently. Targets
without stash ID ports drop the hint.

Targets with `cache_stash` reject `id_policy: folded` (or `automatic` resolving
to folded) with `NCL_TARGET_ID_POLICY`. Dataless stash requests clear no
exclusive reservations in the network monitor, though `StashOnceUnique` can
invalidate a cached copy downstream (Issue L A8.7.1).

## Prefetch, WriteZero and InvalidateHint

| Key | AWSNOOP | Domain | Shape | Target without the opcode |
| --- | --- | --- | --- | --- |
| `prefetch` | `01111` | NSH, SH | One Regular 64-byte line, Modifiable, no W | Local OKAY, no target access |
| `write_zero` | `00111` | NSH, SH, SYS | One Regular 64-byte line, Device or Normal, no W | Full 64-byte zero write with all strobes set |
| `invalidate_hint` | `10010` | NSH, SH | One Regular 64-byte INCR line, Normal Cacheable, no W | Local OKAY, no target access |

All three require `AWLOCK` low, a write channel and enough `AWLEN` bits for a
64-byte line. `WriteZero` and `InvalidateHint` require `AWTAGOP` Invalid.

Prefetch also accepts Transfer with `mte: simplified` or `mte: standard`.
A supporting target with tags sees Transfer in `AWTAGOP`, with no W beats.
A supporting target without tag ports receives the Prefetch on AW.

`prefetch` and `invalidate_hint` also require `AWCACHE`. `write_zero` places
no `AWCACHE` restriction (Issue L A11.1). `invalidate_hint` requires
`write_snoop_width: 5`.
Non-shareable targets enabling these properties with `AWCACHE` require the AMBA
`AWCACHE` mapping (`NCL_TARGET_ATTRIBUTES`).

Targets with any of these three properties reject `id_policy: folded` (or
`automatic` resolving to folded) with `NCL_TARGET_ID_POLICY`. When
`unique_id: true` is set, those targets drive `AWIDUNQ` high on these opcodes.

`prefetch: true` widens `RRESP` to 3 bits to carry `PREFETCHED` (`100`). When
narrow read beats merge into a wider beat, `OKAY` overrides `PREFETCHED`.
`PREFETCHED` survives only when every contributing beat is `PREFETCHED`.
Initiators without `prefetch` see `OKAY` instead.

A `WriteZero` to a target without `write_zero` expands into a 64-byte aligned
INCR write of zeros with full byte strobes. For an SH `WriteZero` at a target
with `AWSNOOP`, the expanded write uses `WriteUniqueFull`, or `WriteUniquePtl`
after a cut. Both dataless and expanded `WriteZero` clear overlapping exclusive
reservations across the 64-byte line. `Prefetch` and `InvalidateHint` clear no
reservations.

## WriteNoSnoopFull and deallocating reads

| Key | Channel and opcode | Domain | Shape | At another target |
| --- | --- | --- | --- | --- |
| `write_no_snoop_full` | AW `WriteNoSnoopFull` (`00001`) | NSH, SYS | One Regular 64-byte line, Normal | Becomes `WriteNoSnoop` (`00000`), also after a cut |
| `deallocation` | AR `ReadOnceCleanInvalid` (`0100`) | SH | Inside one 64-byte line, not FIXED, Normal | Becomes `ReadOnce` (`0000`) |
| `deallocation` | AR `ReadOnceMakeInvalid` (`0101`) | SH | Inside one 64-byte line, not FIXED, Normal | Becomes `ReadOnce` (`0000`) |

All three are data transactions and require `AxLOCK` low.
`write_no_snoop_full` needs an `AWSNOOP` port, `AWCACHE`, a write channel and
enough `AWLEN` bits for a 64-byte line. Non-shareable targets with
`write_no_snoop_full` require the AMBA `AWCACHE` mapping
(`NCL_TARGET_ATTRIBUTES`). `deallocation` needs `shareable: true`, an
`ARSNOOP` port, `ARCACHE` and a read channel.

When `WriteNoSnoopFull` becomes `WriteNoSnoop`, Update keeps dirty tags.

## WriteDeferrable

Set `write_deferrable: true` with `write_snoop_width: 5` to admit
`WriteDeferrable` (`AWSNOOP` `10000`) and widen `BRESP` to 3 bits. Both
initiators and targets need a write channel and enough `AWLEN` bits for 64
bytes. Targets with `write_deferrable` reject `id_policy: folded` (or
`automatic` resolving to folded) with `NCL_TARGET_ID_POLICY`, and drive
`AWIDUNQ` high on `WriteDeferrable` when `unique_id: true` is set.

A legal `WriteDeferrable` uses the SYS domain (`11`), `AWBURST` INCR,
`AWLOCK` low and Device or Normal Non-cacheable `AWCACHE` (`AWCACHE[3:2]`
zero). The address is 64-byte aligned, and the burst carries 64 bytes in `1x64`
through `16x4` transfers. Every active byte lane must have `WSTRB` high.
The initiator rejects malformed address or burst fields with SLVERR before a
target access. The initiator also returns SLVERR if any active strobe is low.
The target can accept AW and W before the initiator reports the strobe error.

Legal requests to a target without `write_deferrable`, or through a pair limit
that cuts 64 bytes, drain their W beats. They then return `UNSUPPORTED` (`111`)
locally with no target access. At a supporting target, `DEFER` (`100`) and
`UNSUPPORTED` (`111`) pass back on `BRESP`. A target timeout with
`on_expiry: error` answers SLVERR, not DEFER.

## StashTranslation and UnstashTranslation

`cache_stash: full` with `untranslated` enables `StashTranslation` (`AWSNOOP`
`01110`). Setting `unstash_translation: true` with `untranslated` and
`write_snoop_width: 5` enables `UnstashTranslation` (`AWSNOOP` `10001`). Both
are dataless hints with no W beats, non-FIXED burst and `AWLOCK` low. They
require `AWMMUVALID` high on `v3` and `v4`. `AWSTASHNID`, `AWSTASHLPID`,
`AWSTASHNIDEN` and `AWSTASHLPIDEN` must be low when present (Issue L A13.9
and A13.10).

With `translation_target` set, both hints reach that target with the full
initiator address and no 64-byte line rounding. For `v1` or `v2` initiators
without `translation_target`, they route through MMU target windows without
line rounding and subtract the window local offset. If the selected target does
not support the hint, the network answers OKAY locally with no target access.
Targets with `unstash_translation` reject `id_policy: folded` (or `automatic`
resolving to folded) with `NCL_TARGET_ID_POLICY`. They drive `AWIDUNQ` high on
`UnstashTranslation` when `unique_id: true` is set.

## Shareable cache

Set `shareable_cache: true` on a read-write endpoint with `shareable: true`,
`AxCACHE`, `ARSNOOP`, `AWSNOOP` and enough `AxLEN` bits for a 64-byte line. It
widens `RRESP` to 3 bits to carry `OKAYDIRTY` (`110`), and also admits
`WriteNoSnoopFull` in NSH and SYS.

| Transaction | Channel and opcode | Domain | Shape | At another target |
| --- | --- | --- | --- | --- |
| ReadShared | AR `0001` | SH | One Regular 64-byte line, Normal | Local SLVERR, no target access |
| ReadClean | AR `0010` | SH | One Regular 64-byte line, Normal | Local SLVERR, no target access |
| WriteBackFull | AW `00011` | SH | One Regular 64-byte line, Normal | Becomes WriteUniqueFull, or WriteUniquePtl after a cut |
| WriteEvictFull | AW `00101` | SH | One Regular 64-byte line, Normal | Drains W and answers OKAY locally, no target access |

All four are data transactions and require `AxLOCK` low. When a pair limit cuts
64 bytes, `ReadShared` and `ReadClean` answer SLVERR locally with no target
access. Under the same cut, `WriteEvictFull` drains W and answers OKAY locally,
and `WriteBackFull` downgrades to `WriteUniquePtl`. Initiators without
`shareable_cache` receive `OKAY` when a target returns `OKAYDIRTY`.
