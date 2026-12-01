# ACE5-Lite extended opcodes

This page describes the optional ACE5-Lite request opcodes configured in the
`axi5` object of `ace5_lite` and `axi5` endpoints. See
[ACE5-Lite interfaces](ace5-lite.md) for the base shareable ports and
[AXI5 interfaces](axi5.md) for the full field list.

The initiator checks the address channel fields of each opcode before target
access. A request that fails these checks returns SLVERR.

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
