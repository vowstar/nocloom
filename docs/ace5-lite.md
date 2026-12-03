# ACE5-Lite interfaces

`protocol: ace5_lite` gives an initiator or a target an ACE5-Lite port. The
basis is the AMBA AXI Protocol Specification, IHI 0022 Issue L. That issue
defines ACE5-Lite as an AXI5 interface with constraints on its properties. An
`ace5_lite` endpoint has the fields of an `axi5` endpoint and takes the same
`axi5` object. See [AXI5 interfaces](axi5.md).

```yaml
transport: {data_width: 32}
initiators:
  - {name: gpu, clock_domain: main, protocol: ace5_lite, data_width: 128}
targets:
  - {name: hn, clock_domain: main, protocol: ace5_lite, data_width: 64,
     attributes: amba, mappings: [{base: '0x0', size: '0x40000000'}]}
```

An `axi5` endpoint can also have shareable transactions. Set `shareable: true`
in its `axi5` object. The table lists the defaults for each protocol and the
additional
ACE5-Lite constraints.

## Fields and constraints

| Field | `axi5` default | `ace5_lite` default | `ace5_lite` rule |
| --- | --- | --- | --- |
| `shareable` | `false` | `true` | Only `true` |
| `write_snoop_width` | 0 | 4 | 4 or 5 on an initiator. 0, 4 or 5 on a target |
| `read_snoop_width` | 0 | 4 | 4 on an initiator. 0 or 4 on a target |
| `priv_inst` | `false` | `false` | Only `false` |
| `pas_width` | 0 | 0 | Only 0 |
| `prot` | `true` | `true` | `true` on a target. An initiator can have `false` |
| `cmo_on_read` | `false` | `false` | See [read cache maintenance](#read-cache-maintenance) |
| `cmo_on_write` | `false` | `false` | See [write cache maintenance](ace5-lite-opcodes.md#write-cache-maintenance) |
| `write_plus_cmo` | `false` | `false` | Requires `cmo_on_write: true` |
| `persist_cmo` | `false` | `false` | Requires `cmo_on_write: true` or `cmo_on_read: true`. See [persistent cache maintenance](ace5-lite-opcodes.md#persistent-cache-maintenance) |
| `cache_stash` | `none` | `none` | `none`, `basic` or `full`. See [cache stashing](ace5-lite-opcodes.md#cache-stashing) |
| `stash_nid`, `stash_lpid` | `false` | `false` | Require `cache_stash: full` |
| `prefetch`, `write_zero` | `false` | `false` | See [Prefetch, WriteZero and InvalidateHint](ace5-lite-opcodes.md#prefetch-writezero-and-invalidatehint) |
| `invalidate_hint` | `false` | `false` | Requires `write_snoop_width: 5` |
| `write_no_snoop_full`, `deallocation` | `false` | `false` | See [WriteNoSnoopFull and deallocating reads](ace5-lite-opcodes.md#writenosnoopfull-and-deallocating-reads) |
| `write_deferrable` | `false` | `false` | Requires `write_snoop_width: 5`. See [WriteDeferrable](ace5-lite-opcodes.md#writedeferrable) |
| `unstash_translation` | `false` | `false` | Requires `untranslated` and `write_snoop_width: 5`. See [translation stashing](ace5-lite-opcodes.md#stashtranslation-and-unstashtranslation) |
| `shareable_cache` | `false` | `false` | Requires `shareable: true`, read and write channels and AxSNOOP. See [shareable cache](ace5-lite-opcodes.md#shareable-cache) |

Invalid base interface properties give `NCL_AXI5_PROPERTIES`. Invalid extended
opcode combinations give `NCL_ACE5_LITE_OPCODES`. On both
protocols, `write_snoop_width` is 0, 4 or 5 and `read_snoop_width` is 0 or 4.
`cache_line_bytes` other than 64 gives `NCL_AXI5_UNSUPPORTED`. The other fields
of the `axi5` object have the same values and rules as on `axi5`. See
[data side ports](axi5.md#data-side) and
[transaction byte limits](axi5.md#constraints).

## Ports

| Field | Initiator ports | Target ports |
| --- | --- | --- |
| `shareable: true` | AWDOMAIN and ARDOMAIN inputs, 2 bits | AWDOMAIN and ARDOMAIN outputs, 2 bits |
| `write_snoop_width: 4` or `5` | AWSNOOP input, 4 or 5 bits | AWSNOOP output, 4 or 5 bits |
| `read_snoop_width: 4` | ARSNOOP input, 4 bits | ARSNOOP output, 4 bits |
| `cmo_on_write: true` | AWCMO input, 2 bits | AWCMO output, 2 bits |
| `cmo_on_write` and `persist_cmo` | BCOMP, BPERSIST outputs | BCOMP, BPERSIST inputs |
| `stash_nid: true` | AWSTASHNID (11), AWSTASHNIDEN inputs | AWSTASHNID (11), AWSTASHNIDEN outputs |
| `stash_lpid: true` | AWSTASHLPID (5), AWSTASHLPIDEN inputs | AWSTASHLPID (5), AWSTASHLPIDEN outputs |
| `prefetch: true` or `shareable_cache: true` | RRESP widened to 3 bits | RRESP widened to 3 bits |
| `write_deferrable: true` | BRESP widened to 3 bits | BRESP widened to 3 bits |

No interface has AxBAR ports. Issue L has no barrier transactions.

## Legal transactions

An initiator admits the transactions in the table below. NSH is Non-shareable
(`00`), SH is Shareable (`01` or `10`) and SYS is System (`11`).

| Channel | Transaction | AxSNOOP | AxDOMAIN | Condition |
| --- | --- | --- | --- | --- |
| AR | ReadNoSnoop | `0000` | NSH, SYS | None |
| AR | ReadOnce | `0000` | SH | ARLOCK is 0, not FIXED |
| AR | ReadExclusive | `0000` | NSH, SYS | ARLOCK is 1 |
| AW | WriteNoSnoop | `0000` | NSH, SYS | None |
| AW | WriteUniquePtl | `0000` | SH | AWLOCK is 0, not FIXED |
| AW | WriteUniqueFull | `0001` | SH | AWLOCK is 0, not FIXED |
| AW | WriteExclusive | `0000` | NSH, SYS | AWLOCK is 1 |

The initiator also admits the optional read cache maintenance operations below
and the optional [ACE5-Lite extended opcodes](ace5-lite-opcodes.md). It answers
other requests itself with SLVERR and does not send them to a target. An
unlisted
AxSNOOP value is refused. NSH or SYS `0001` requires `write_no_snoop_full`
or `shareable_cache`. SH requests in this table require AxLOCK 0 and a
non-FIXED burst.

A refused data read gets its declared number of beats with data 0. This
includes a read with an unlisted ARSNOOP value. The exception is ARSNOOP
`1010` on an initiator with `cmo_on_read`, which gets one transfer as a
[maintenance operation](#read-cache-maintenance). A refused write gives its B
after the initiator takes all of its beats.
See [AXI port and admission details](protocols.md#axi-port-and-admission-details).

The network does not check AxDOMAIN against the memory type of AxCACHE. The
initiator must send a legal pair of table A8.7, for example SYS for a Device
request. A target with
AxDOMAIN ports and AxCACHE ports needs `attributes: amba`, so that the network
keeps the memory type of AxCACHE. Another mapping gives `NCL_TARGET_ATTRIBUTES`.

The initiator carries AxDOMAIN with each packet of the request. The value
reaches the target unchanged, and `01` and `10` stay apart.

## WriteUniqueFull

A WriteUniqueFull must be one Regular write of a full 64-byte cache line. The
network keeps the opcode only while the request has that shape.

| Place | Check | When the check fails |
| --- | --- | --- |
| Initiator | The address is aligned to 64 bytes. The beats are full width with 64 bytes in total, or one beat of 64 bytes on a wider port | The request travels as a WriteUniquePtl |
| Target | The packet still holds the whole line in full-width beats, or in one beat of 64 bytes on a wider port | AWSNOOP is `0000`, which is a WriteUniquePtl |

A WRAP burst that starts inside the line travels as a WriteUniquePtl. A packet
limit can split a line, and then each packet is a WriteUniquePtl. Downgrading an
admitted WriteUniqueFull to WriteUniquePtl preserves the
write and loses the whole-line hint. The network does not check that all
write strobes are set. That is a rule for the initiator.

## Initiators and targets without the signals

| Case | Result |
| --- | --- |
| The initiator has neither AxDOMAIN nor seven-bit HPROT | The domain comes from AxCACHE. AxCACHE[3:2] at `00` gives SYS (`11`). Other values give NSH (`00`). This follows Issue L, A8.3.4 |
| The initiator has no AxSNOOP port | The opcode is `0000` |
| The target has no AxDOMAIN port | Ordinary reads and writes omit the domain and WriteUniqueFull hint. See [read cache maintenance](#read-cache-maintenance) for requests that use AxSNOOP |
| The target has no AxSNOOP port | The target gets the domain. A WriteUniqueFull arrives as a WriteUniquePtl |

An APB initiator sends AxCACHE `0000`, so its requests are SYS. Four-bit AHB
initiators also use the AxCACHE rule.

Seven-bit AHB5 HPROT identifies Device memory with HPROT[3] low. Those
requests are SYS. For Normal memory, HPROT[6] low gives Non-shareable (`00`)
and HPROT[6] high gives Outer Shareable (`10`). The same rule applies to
cacheable and non-cacheable Normal memory. The target keeps AxCACHE and
drives AxSNOOP `0000` for these requests.

A Shareable AHB5 exclusive can use `exclusive: network`. If an AXI target
has AxDOMAIN and uses `exclusive: target`, the network returns ERROR without
target access. Shareable requests on that interface cannot carry AxLOCK.

## Legal targets

A data read or write can go to any target that the initiator reaches.

| Target | What it receives |
| --- | --- |
| `ace5_lite`, or `axi5` with `shareable: true` | AxDOMAIN and AxSNOOP as above |
| `axi5` without `shareable`, `axi4`, `axi3` | A normal read or write |
| `axi4_lite`, APB, AHB, Wishbone and TileLink | A normal read or write after the protocol conversion of the target |

## Read cache maintenance

Set `axi5: {cmo_on_read: true}` on the initiator and each target that handles
these operations. This works on `ace5_lite` and `axi5`. The default is
`false`. An enabled endpoint needs a read channel, ARCACHE, a four-bit
ARSNOOP port and enough ARLEN bits to describe a 64-byte line. ARSNOOP
defaults to four bits when enabled. A target keeps ARCACHE with
`attributes: amba`.

| Operation | ARSNOOP | ARDOMAIN |
| --- | --- | --- |
| CleanShared | `1000` | NSH or SH |
| CleanInvalid | `1001` | NSH or SH |
| MakeInvalid | `1101` | NSH or SH |

Issue L A3.1.8, A8.2 and A9.3 require one Regular cache line in Normal
memory with ARLOCK low. A port narrower than 64 bytes uses full-width
beats. A wider port uses one 64-byte beat. INCR starts at the line base.
WRAP starts at a beat boundary within the line and has at least two beats.
Without ARDOMAIN, a maintenance request is NSH.

The line must fit one reachable mapping on an enabled target. A target
without ARDOMAIN can receive NSH operations. A target with ARDOMAIN can
also receive SH operations. The target receives one INCR request for the
whole line at its local address, sized for its port width. It must return
one R transfer with RLAST high, as Issue L A9.7 requires, whatever the ARLEN.
Packet limits on data transfers leave this single maintenance request intact.

The initiator receives one R transfer with its ID, RLAST high and RDATA
zero. The network waits for the target's response and returns its status
using the normal read response mapping. A malformed operation or a line
with no eligible target returns one SLVERR transfer locally. No target
receives a read for it.

ARSNOOP `1010` (CleanSharedPersist) requires `persist_cmo: true` in addition to
`cmo_on_read: true`. Without `persist_cmo`, an initiator with `cmo_on_read`
handles it as a malformed operation and returns one SLVERR transfer, whatever
the ARLEN. Without `cmo_on_read`, the maintenance opcodes in the table and
`1010`
are refused as data reads. An unsupported data read returns its declared
number of beats with SLVERR and zero data. The
[extended opcodes](ace5-lite-opcodes.md) have their own enable conditions.

## Refused definitions

| Definition | Diagnostic |
| --- | --- |
| `dvm`, `coherency_connection` | `NCL_AXI5_UNSUPPORTED` |
| `storage_cmo` | `NCL_AXI5_UNSUPPORTED` (and `NCL_AXI5_PROPERTIES` on `ace5_lite`) |
| `protocol: ace5_lite_dvm`, `ace5_lite_acp`, `ace5`, `ace` or `ace_lite` | `NCL_UNSUPPORTED_PROTOCOL` |

Configuration errors for an endpoint with `cmo_on_read` give
`NCL_AXI5_PROPERTIES`. Invalid extended opcode combinations give
`NCL_ACE5_LITE_OPCODES`. Target AxCACHE mappings other than AMBA on required
endpoints give `NCL_TARGET_ATTRIBUTES`.

The [AXI5 property table](axi5-properties.md) gives the class of each property.
