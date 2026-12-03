# AXI5 untranslated transactions

AXI5 and ACE5-Lite endpoints support untranslated transactions (IHI 0022
Issue L, chapter A13) through `axi5.untranslated`. Setting `untranslated` to
`v1`, `v2`, `v3` or `v4` adds MMU request ports and, for `v2` through `v4`,
three-bit BRESP and RRESP ports. Without `untranslated` (default `none`), an
endpoint generates no MMU ports and keeps two-bit responses unless an
[ACE5-Lite extended opcode](ace5-lite-opcodes.md) widens them.

```yaml
initiators:
  - name: dma
    clock_domain: main
    protocol: axi5
    data_width: 64
    address_width: 40
    translation_target: smmu
    axi5: {untranslated: v3, sid_width: 16, ssid_width: 8, mmu_flow: true}
targets:
  - name: smmu
    clock_domain: main
    protocol: axi5
    data_width: 64
    address_width: 40
    id_width: 6
    attributes: amba
    mappings: [{base: "0x0", size: "0x10000"}]
    axi5: {untranslated: v3, sid_width: 16, ssid_width: 8, mmu_flow: true}
```

## Fields and signals

| Place | Field | Values | Default | Effect |
| --- | --- | --- | --- | --- |
| `axi5` | `untranslated` | `none`, `v1`, `v2`, `v3`, `v4` | `none` | Version of the MMU signals on AW and AR |
| `axi5` | `sid_width` | 0 to 32 | 0 | Width of AWMMUSID and ARMMUSID |
| `axi5` | `ssid_width` | 0 to 20 | 0 | Width of AWMMUSSID and ARMMUSSID, with AWMMUSSIDV and ARMMUSSIDV when nonzero |
| `axi5` | `mmu_flow` | Boolean | `false` | Adds AxMMUATST on `v1`, or AxMMUFLOW on `v2` through `v4` |
| Initiator | `translation_target` | Target name | None | Sends untranslated requests to this target regardless of address |

Setting a nonzero `sid_width`, a nonzero `ssid_width` or `mmu_flow: true`
without `untranslated` gives `NCL_AXI5_UNTRANSLATED`. A `sid_width` above 32 or
`ssid_width` above 20 gives `NCL_AXI5_PROPERTIES`.

| Signal | `v1` | `v2` | `v3` | `v4` | Notes |
| --- | --- | --- | --- | --- | --- |
| AxMMUSECSID | Present | Present | Present | Present | 1 bit. Width 2 requires RME, which is rejected |
| AxMMUSID | Optional | Optional | Optional | Optional | Width `sid_width`, zero-extended to wider targets |
| AxMMUSSIDV, AxMMUSSID | Optional | Optional | Optional | Optional | Present when `ssid_width` is above 0. AxMMUSSID zero-extends to wider targets, and both are 0 from initiators with `ssid_width: 0` |
| AxMMUATST | Optional | Absent | Absent | Absent | 1 bit with `mmu_flow: true` |
| AxMMUFLOW | Absent | Optional | Optional | Optional | 2 bits with `mmu_flow: true`: `00` Stall, `01` ATST, `10` NoStall, `11` PRI |
| AxMMUVALID | Absent | Absent | Present | Present | 1 bit. High for an untranslated request, low for a physical request |
| 3-bit BRESP and RRESP | Absent | Present | Present | Present | Carries TRANSFAULT (`3'b101`) |

Version `v4` without RME and GDI has the `v3` signal set. AxMMUPM requires GDI
and AxMMUPASUNKNOWN requires RME. `rme` and `gdi` give `NCL_AXI5_UNSUPPORTED`.
See [translation stashing](ace5-lite-opcodes.md#stashtranslation-and-unstashtranslation)
for `StashTranslation` and `unstash_translation`.

## Target selection

An MMU endpoint is an `axi5` or `ace5_lite` endpoint with `untranslated` set
(`v1` through `v4`). Every other endpoint is a non-MMU endpoint. A translation
target is an MMU target named by an initiator's `translation_target` field.

A request is untranslated when the initiator uses `v1` or `v2`, or when the
initiator uses `v3` or `v4` and AxMMUVALID is 1. Every other request is a
physical request.

| Initiator | `translation_target` | Untranslated request | Physical request |
| --- | --- | --- | --- |
| `v1`, `v2` | Set | Goes to `translation_target` with full initiator address | Not possible |
| `v1`, `v2` | Omitted | Decodes through the address map. Windows of MMU targets accept it. Non-MMU windows give DECERR, or SLVERR with `slverr_only`, without target access | Not possible |
| `v3`, `v4` | Required | Goes to `translation_target` with full initiator address | Decodes through the address map |

A `v3` or `v4` initiator without `translation_target` gives
`NCL_AXI5_UNTRANSLATED`. Setting `translation_target` on a non-MMU initiator,
or naming an unknown, unconnected or non-MMU target, also gives
`NCL_AXI5_UNTRANSLATED`. A `v1` or `v2` initiator with more than one burst in
flight and without `translation_target` needs a connected MMU target, or
validation fails with `NCL_AXI5_TRANSLATION_TARGET`.

The translation target receives the complete initiator address without local
offset subtraction. Its `address_width` must be at least the `address_width` of
every initiator that uses it as a translation target. Narrower targets give
`NCL_AXI5_UNTRANSLATED`. Physical requests that hit a `v3` or `v4` target's own
mapping arrive with AxMMUVALID 0 and normal local offset subtraction.

The generated map and bundle record configured translation targets in
`definition.translation_targets` and routing rules in
`definition.contract.connectivity`. See [map fields](map-fields.md).

## Version pairs

| Initiator to target | Result |
| --- | --- |
| Same version | MMU fields implemented at both endpoints pass through. Wider target IDs are zero-extended |
| `v1` to `v2`, `v3`, `v4` | AxMMUATST 0 drives AxMMUFLOW `00` (Stall) and 1 drives `01` (ATST). AxMMUVALID is 1 on `v3` and `v4` |
| `v2` to `v3`, `v4` | Shared MMU fields pass through and AxMMUVALID is 1 at the target |
| `v3` to `v4`, `v4` to `v3` | Shared MMU fields pass through |
| `v2` to `v1` | Rejected when the initiator has `mmu_flow: true`, because NoStall (`10`) and PRI (`11`) have no `v1` encoding. Accepted when `mmu_flow` is `false`, driving AxMMUATST 0 on a `v1` target with `mmu_flow: true` |
| `v3`, `v4` to `v1`, `v2` | Rejected, because a `v1` or `v2` target has no AxMMUVALID port |
| Non-MMU initiator to `v1`, `v2` | Rejected, because a `v1` or `v2` target treats every request as untranslated |

A target's `sid_width` and `ssid_width` must be at least the widths of every
initiator whose untranslated requests reach it. Rejected version pairs and
narrow target widths give `NCL_AXI5_UNTRANSLATED`.

## Response codes

Untranslated traffic widens internal responses to three bits when a `v2` through
`v4` initiator with `mmu_flow: true` reaches a matching target. Three-bit
ACE5-Lite response properties also widen internal responses to three bits (see
[ACE5-Lite extended opcodes](ace5-lite-opcodes.md)). Other networks keep two-bit
internal responses, while `v2` through `v4` endpoints still expose three-bit
BRESP and RRESP ports.
Issue L, A13.6.4, allows TRANSFAULT (`3'b101`) only for untranslated requests
with PRI flow (AxMMUFLOW `11`). If a target returns TRANSFAULT to a non-PRI or
physical request, or when no PRI pair exists, the network converts it to SLVERR
(`3'b010` on three-bit ports).

| Combination point | Rule |
| --- | --- |
| Beat merge or split write | Any DECERR returns DECERR. All OKAY returns OKAY, and all TRANSFAULT returns TRANSFAULT. Any SLVERR, or mixed TRANSFAULT and OKAY, returns SLVERR |
| Multi-beat read at initiator | Issue L, A13.6.4, requires TRANSFAULT on all beats of a read or none. If beat 0 is TRANSFAULT, every later beat returns TRANSFAULT with zero data. If beat 0 is not TRANSFAULT, any later TRANSFAULT beat returns SLVERR with zero data |
| `slverr_only: true` | DECERR and TRANSFAULT convert to SLVERR at that initiator |
| Error log | Class `translation_fault` (bit 7 of `STATE`, value 8 in `record_class`) captures target TRANSFAULT responses on untranslated PRI requests. See [error log registers](error-log-registers.md#error-classes) |

## Ordering, widths and limits

| Topic | Rule |
| --- | --- |
| Target ID policy | A translation target forbids `id_policy: folded` and rejects `automatic` if it resolves to folded (`NCL_TARGET_ID_POLICY`) |
| Exclusive access | When `translation_target` is set, untranslated exclusives go to the translation target. A translation target accepts `exclusive: target` or `none` and rejects `exclusive: network` (`NCL_TARGET_EXCLUSIVE`) |
| Flows and regions | Untranslated requests sent to a `translation_target` use target flow 0 and drive AxREGION 0 when `region_port` is set |
| Read cache maintenance | Untranslated read cache maintenance operations need `cmo_on_read: true` on `translation_target` (and `shareable: true` when shareable), or the initiator returns SLVERR locally |
| Read interleaving | An initiator with `translation_target` excludes `read_interleaving_disabled` and `read_block_words` (`NCL_TARGET_READ_INTERLEAVE`) |
| Width conversion, splitting and clock crossings | Any supported AXI5 data width pair works. MMU signals keep their values through width conversion, packet splitting and clock domain crossings |
| Separate paths | Translation targets work in networks with [separate read and write paths](read-write-paths.md) |
