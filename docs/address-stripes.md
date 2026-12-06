# Address stripes

A striped region spreads one global address range across a power-of-two count
of target flows in equal stripes. Each member sees one compact local address
interval. See [axi4_stripes.yaml](../examples/axi4_stripes.yaml).

## Terms

| Term | Meaning |
| --- | --- |
| Region | One entry of `address_stripes`: global bytes from `base` up to `base + size`, excluding the end |
| Member | One [target flow](network.md#endpoint-flows) in the region. List order sets index 0 to N minus 1, where N is the member count |
| Stripe | A block of G bytes, where G is `stripe_bytes`. Stripes rotate across members 0 to N minus 1 and repeat |
| Region offset | Global byte address minus `base` |
| Member offset | Compact byte offset `m` within one member, from 0 up to `size / N`, excluding the end |
| Target byte address | Byte address seen by the member target: `members[h].local_address + m` |
| Local interval | Compact local addresses of one member, from `local_address` up to `local_address + size / N`, with no holes |

## Definition

`address_stripes` is a top-level list, not a field on a target. A target that
belongs to a region can omit `mappings`. Write `base`, `size` and
`local_address` as quoted address strings, and `stripe_bytes`, `line_bytes` and
`flow` as unquoted decimal integers. See [input rules](definition.md#input-rules).

```yaml
address_stripes:
  - name: dram
    base: '0x80000000'
    size: '0x80000000'
    stripe_bytes: 256
    line_bytes: 64
    members:
      - {target: ddr0, local_address: '0x0'}
      - {target: ddr1, local_address: '0x0'}
      - {target: ddr2, local_address: '0x0'}
      - {target: ddr3, local_address: '0x0'}
```

| Field | Meaning |
| --- | --- |
| `name` | Region name, unique across `address_stripes` |
| `base` | First global byte address of the region |
| `size` | Region size in bytes |
| `stripe_bytes` | Stripe size G in bytes |
| `line_bytes` | Optional cache line size for the [cache line check](#cache-lines) |
| `members` | Ordered member list |
| `members[i].target` | Target name |
| `members[i].flow` | Target flow index. Default 0 |
| `members[i].local_address` | First local byte address on that member. Default 0 |

## Address formulas

Let `a` be the region offset, `N = 2^k` the member count and `G = 2^g` the
stripe size. `a[x:y]` denotes bits `x` down to `y` of `a`.

```text
Region offset a:  [ bits from g+k up | member h (k bits) | a[g-1:0] ]
Member offset m:  [ bits from g+k up                     | a[g-1:0] ]
```

| Value | Formula | Address bits |
| --- | --- | --- |
| Member index h | `floor(a / G) mod N` | `a[g+k-1:g]` |
| Member offset m | `floor(a / (G*N)) * G + a mod G` | Bits of `a` from bit `g+k` up, joined to `a[g-1:0]` |
| Target byte address | `members[h].local_address + m` | |
| Global address | `base + (floor(m / G) * N + h) * G + m mod G` | `base` plus bits of `m` from bit `g` up, then `h` (`k` bits), then `m[g-1:0]` |

Each global byte in the region maps to one member and one target byte address.
Each local address in a member interval maps back to one global byte. For the
example above (`N = 4`, `k = 2`, `G = 256`, `g = 8`, so bits `9:8` pick `h`
and bits `7:0` stay at the bottom):

| Global address | Region offset a | Member h | Target | Member offset m | Target byte address |
| --- | --- | --- | --- | --- | --- |
| `0x80000000` | `0x0` | 0 | `ddr0` | `0x0` | `0x0` |
| `0x80000100` | `0x100` | 1 | `ddr1` | `0x0` | `0x0` |
| `0x80000340` | `0x340` | 3 | `ddr3` | `0x40` | `0x40` |
| `0x80000740` | `0x740` | 3 | `ddr3` | `0x140` | `0x140` |

With `local_address: '0x1000'` on `ddr3`, global `0x80000740` reaches `ddr3`
at target byte address `0x1140` (`0x1000 + 0x140`).

## Shape rules and protocols

| Item | Rule |
| --- | --- |
| Member count N | Power of two from 2 to 256 |
| `stripe_bytes` G | Power of two up to `2^30`, at least the [alignment word](packets.md#bounded-packets) of every reaching initiator and member pair |
| `base` and `size` | `base` aligns to `G * N`. `size` is a nonzero multiple of `G * N`. `base + size` fits top-level `address_width` (up to 48 bits) and each reaching initiator's `address_width` |
| `local_address` | Aligns to G. The local interval fits the member target `address_width` |
| Members | Distinct `(target, flow)` pairs. Members share one protocol, data width, access direction, `read_side_effects` setting and `exclusive` mode (`none`, `network` or `target`) |
| Member capacity | Members can use different `max_outstanding` and `capacity_split` values. Each member keeps its own [target capacity](target-capacity.md) layout |
| `when` | Not allowed on a region |
| Member protocol | `axi4`, `axi3` and `axi4_lite` are supported. `axi5`, `ace5_lite`, APB, AHB, Wishbone and TileLink are rejected |
| Reaching initiator | `axi4`, `axi3` and `axi4_lite` initiators can reach a striped region. Partial reachability reports `NCL_STRIPE_CONNECTIVITY` first. A fully connected route class with another initiator protocol reports `NCL_STRIPE_SHAPE` |
| Target read interleave | Networks with `address_stripes` reject `read_interleaving_disabled` and `read_block_words` on targets |

Several flows of one target can appear as distinct members of a region. `axi4`
and `axi3` target flows share one port set. `axi4_lite` target flows have one
port set per flow.

## Regions in the address map

| Item | Rule |
| --- | --- |
| Connectivity | Every route class that reaches one member must reach all members of the region. At least one route class must reach each region |
| Unreached initiator | Does not decode the region. Accesses to the region are decode misses |
| Global overlap | A region cannot overlap any target mapping or another region |
| Nested blocks | The [smaller block first](address-map.md#overlap-and-packet-boundaries) rule does not apply to regions |
| Local aliases | Another mapping or region can overlap a member's local interval on the same target flow unless `line_bytes` is set. An ordinary mapping has its own `local_base`. A stripe row gives `local_base` for each member |
| Default target | A named [default target](address-map.md#default-target-behavior) uses the four-step order. It checks reachable unshadowed routing windows below the initiator limit, then reachable stripes below that limit, then full-width unshadowed routing windows, then full-width stripes. Stripe ties pick smallest `stripe_bytes` then lowest first-stripe base. A winning stripe uses its first stripe window |
| Automatic default | Uses the same four-step order across connected targets. It picks a region member when no reachable unshadowed routing window fits the initiator limit (or across the full width if none fits). Ties pick smallest `stripe_bytes`, lowest first-stripe base, then target name |
| Local miss completion | A region counts as one routing window for the [4 KiB rule](address-map.md#decode-misses). Local completion requires each reached region to start and end on 4 KiB boundaries |
| Routing windows | Every striped region in the network counts N routing windows toward the 256-window limit of any multi-burst initiator |
| Multi-page regions | Regions can start or end inside a page and span several pages with any valid G. Bytes outside the region follow their own mapping or miss rule |

## Packets and responses

| Case | Behavior |
| --- | --- |
| INCR | Cut at every G-byte stripe boundary. A packet that starts in a gap ends before the next reachable window. Later mapped beats reach their own target, whether the default target is automatic or named |
| WRAP within one stripe | Normal WRAP rules when the [container](packets.md#bounded-packets) fits one stripe |
| WRAP wider than one stripe | Decomposed to INCR runs in wrap order, then cut at stripe boundaries |
| FIXED | One packet on one member because every beat shares one address |
| Width and narrow beats | Normal conversion and packing rules for each initiator and member pair. [Source packing](width-conversion.md#width-transformation-details) of narrow WRAP reads and writes applies to a region only when it applies to every member |
| Exclusive within one stripe | Requires a member with `exclusive: network` or `exclusive: target` and an initiator that supports exclusives. The monitor uses the target byte address |
| Exclusive across a stripe boundary | Returns SLVERR with no target access |
| Member change | A packet targeting another member waits until all earlier packets of its burst answer |
| Responses | One B per write with merged error code. Reads keep beat count, original RLAST and per-beat response codes |

## Cache lines

Set `line_bytes` to L to keep each aligned L-byte cache line on one member. L
must be a power of two that divides G and `base`. When `line_bytes` is set,
validation also rejects any local alias on the same target flow. The check adds
no logic.

## Outputs and diagnostics

Output size is independent of stripe count. A region adds one entry in map
`definition.stripes` and stripe member rows in `definition.targets`. Each
reaching initiator gets one region row in the
[address table](outputs.md#address-table-format) and seven macros in its
[C header](c-headers.md#striped-regions).
[IP-XACT](ipxact.md) rejects definitions with striped regions.

| Condition | Code | Field |
| --- | --- | --- |
| Invalid or duplicate region name | `NCL_NAME_INVALID`, `NCL_NAME_COLLISION` | `address_stripes[i].name` |
| Invalid shape, protocol, reaching initiator or member mismatch | `NCL_STRIPE_SHAPE` | Region, member or `initiators[i].protocol` |
| Partial route-class connectivity across members | `NCL_STRIPE_CONNECTIVITY` | `connectivity` entry |
| No route class reaches the region | `NCL_CONNECTIVITY_UNUSED_TARGET` | `address_stripes[i]` |
| Global overlap with a mapping or another region | `NCL_ADDRESS_OVERLAP` | `address_stripes[i]` |
| Failed `line_bytes` rule or local alias with `line_bytes` | `NCL_STRIPE_LINE` | `address_stripes[i].line_bytes` |
| Target sets `read_interleaving_disabled` or `read_block_words` | `NCL_TARGET_READ_INTERLEAVE` | Target field |
| Over 256 routing windows for a multi-burst initiator | `NCL_AXI4_CAPACITY_COMBINATION` | `initiators[i].max_outstanding` or `transport.max_outstanding` |
| IP-XACT validation, generation or `add_ipxact` | `NCL_IPXACT_STRIPE` | `address_stripes[0]` |

## Limits

| Case | Behavior |
| --- | --- |
| Single burst | One burst uses one member at a time across stripe boundaries |
| Same-ID stream | A burst to a new member waits until earlier bursts of the same [ordering key](transactions.md#initiator-capacity) answer |
| Different IDs | Bursts with distinct IDs can run on different members in parallel |
