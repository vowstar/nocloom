# Target capacity

Each target sets `max_outstanding` in the units listed below.
The default is 1, and targets do not inherit
`transport.max_outstanding`.

Related manuals: [Transactions](transactions.md),
[Read responses](read-responses.md),
[Read and write paths](read-write-paths.md#capacity),
[Width conversion](width-conversion.md#width-transformation-details),
[Link loads](link-loads.md#occupancy).

## Limits by protocol

| Target protocol | `max_outstanding` | Capacity and buffering |
| --- | --- | --- |
| `axi4`, `axi3` | 1 to 16, or 32, 64 or 128 | Shared across reads and writes, or split with `capacity_split` |
| `axi5`, `ace5_lite` | 1 to 16 | Shared across reads and writes |
| `axi4_lite` | 1 to 256 | One direction at a time |
| `tl_ul`, `tl_uh` | 1 to 16 packet contexts | Shared across reads and writes |
| Pipelined `wishbone` | 1 to 16 requests in flight | One direction at a time |
| `apb5`, `apb4`, `apb3`, `apb2`, `ahb_lite`, `ahb5`, classic `wishbone` | 1 | One packet uses the bus at a time |

With tagged classic Wishbone, a second bank can queue a write packet while the
current packet owns the bus. Back-to-back APB can queue a write and hold a
completed response for the network. Both adapters accept only the configured
value 1.

At the AXI4-Lite limit of 256 packets, the FIFO index needs eight bits.

AXI5 and ACE5-Lite targets share admission capacity across reads and writes.
At capacity 1 they use single-entry storage. At 2 to 16 they use slot tables.
Both protocols reject `capacity_split` and capacities above 16
with `NCL_AXI4_CAPACITY`. This limit also applies to targets configured
without optional AXI5 channels or attributes.

For `axi4` and `axi3` targets, storage and two protocol rules depend on
`max_outstanding` and [`capacity_split`](#split-read-and-write-pools):

| Layout | Trigger (`axi4` and `axi3`) | Same-width narrow WRAP read packing | Local-read service |
| --- | --- | --- | --- |
| Single-entry or slot-table layout | `max_outstanding` 1 to 16 without `capacity_split` | Supported (AXI4 only, [Width conversion](width-conversion.md#width-transformation-details)) | In arrival order |
| Row-table layout | `max_outstanding` 32, 64 or 128, or any `capacity_split` | [Source replay or target merging](width-conversion.md#width-transformation-details), depending on the route | Alternates turns with target reads |

Row-table targets merge widths inside the outlet when the route needs it.
The row quotas also govern merged requests.

Values outside these limits fail with `NCL_AXI4_CAPACITY`, with two
protocol-specific rules. APB, AHB and classic Wishbone targets with
`max_outstanding` from 2 to 16 fail with `NCL_AXI4_CAPACITY_COMBINATION`
instead. TileLink targets outside 1 to 16 fail with `NCL_TILELINK_PROFILE`
instead.

All flows of a target share its `max_outstanding` limit. On normal completion at
capacity 1,
a [full AXI](protocols.md) target frees an entry when its final response leaves.
With `max_outstanding` above 1, the entry returns to the pool in the cycle
after the final response leaves.

For a standalone read merger, that response
is the final network beat. A
[report timeout](timeout-and-progress.md#target-timeouts)
can reclaim an entry without a response.

On an AXI5 or ACE5-Lite target, an `atomic: target` operation normally holds
one capacity entry until B and any required R leave. Every native atomic
occupies a write slot. Only operations that return read data also occupy a
read slot. A [TL-UH target](tilelink-uh-targets.md) gives each atomic one
packet context instead. AXI4-Lite changes direction only after all
earlier packets have answered.

## Split read and write pools

By default, reads and writes share one target pool of `max_outstanding`
entries. Set `targets[].capacity_split` on a read-write `axi4` or `axi3` target
to assign separate pools. The C++ type is `TargetCapacitySplit`.

```yaml
targets:
  - name: mem
    clock_domain: main
    protocol: axi4
    data_width: 512
    attributes: amba
    max_outstanding: 64
    capacity_split: {reads: 32, writes: 32}
    mappings: [{base: "0x0", size: "0x1000000"}]
```

| Rule | Requirement |
| --- | --- |
| Protocol and access | Read-write `axi4` or `axi3` target only (`access` absent or `read_write`) |
| Values | `reads >= 1`, `writes >= 1`, and `reads + writes == max_outstanding` |
| Rejection code | `NCL_AXI4_CAPACITY` on invalid values, other protocols, `read_only` or `write_only` |

With `capacity_split`, reads and writes do not contend for a shared last entry,
and the [turn rule](read-write-paths.md#capacity) does not apply.

The map records configured splits in
`definition.outstanding.target_capacity_splits.<target>`, and records pool
behavior in `definition.contract.capacity`,
`definition.contract.target_outstanding.pool` and
`definition.contract.target_outstanding.split`. In the
[link load report](link-loads.md#occupancy), `targets[].limit` uses total
`max_outstanding`, even with `capacity_split`.

## Local read completion

A local read is a read rejected by the target adapter without sending AR.
Examples are decode misses on a default target and refused transfers. On normal
completion, the
entry remains occupied until the final local response leaves.

A local read waits for earlier reads that issued AR to receive their target
beats. Earlier local reads have no target response and complete in arrival
order. For RID mismatches, see
[unexpected target response IDs](read-responses.md#unexpected-target-response-ids).

| Full AXI mode | Service alongside ready target reads | Later target AR while a local read waits |
| --- | --- | --- |
| All `axi5` and `ace5_lite` targets, and `axi4` or `axi3` single-entry or slot-table layout | Answers in arrival order without alternating turns | Does not block later target AR |
| `axi4` or `axi3` row-table layout | A buffered target tail delays a local read. Per-ID selection checks tails of the same target ID. A single read order checks all buffered tails. Ready local reads alternate with target reads waiting in the [read response buffer](#storage) | With per-ID selection, later ARs of the same target ID wait. With one read order, all later ARs wait |

When a network has a row table, the map and bundle record the layout, quotas
and local response rules by name in
`definition.contract.target_outstanding.targets`. A shared pool has
`shared_slots`. A split pool has `read_slots` and `write_slots`.
The `local_read_completion`, `local_read_buffer_wait` and `local_read_ar_wait`
fields give the read rules. A pooled target uses its logical ID key for this wait.

The `width_merge` field distinguishes merging in the row table from a
standalone merger. The latter records `read_merge_contexts` and
`write_merge_contexts` for the directions it serves.
The row table uses its two read response words for merged reads as well.

## Storage

Let `K` be `max_outstanding`, and let `R` and `W` be `capacity_split.reads` and
`capacity_split.writes`. Let `L` be `K` for a shared pool, or `R` for reads and
`W` for writes when split.

For the slot-table layout, `K` of 1 uses single-entry storage. Values from 2
to 16 use separate read and write slot tables of `K` slots each, with optional
saved-word WRAP replay storage. Saved-word replay uses no admission capacity.
For the row-table layout (`K` of 32, 64 or 128, or any `capacity_split`),
storage scales as below.

| Storage part | Size (row-table layout) |
| --- | --- |
| Row table | `K` shared rows, or `R` read rows plus `W` write rows when split, each holding packet metadata and occupancy |
| Order queue | `K` shared items, or `R` read plus `W` write items when split, each holding a row index, state tag and target ID key |
| Read response buffer | Two target-width words shared across reads on read-capable targets, plus one active local-read state |
| Write response hold | One output stage, plus one waiting B stage on write-capable targets |
| Pooled IDs ([`id_policy: pooled`](transactions.md#target-identifiers)) | `min(L, 2^id_width)` ID-pool slots per direction, each with a target ID key and live count |

Some targets bypass an empty read response buffer without an extra cycle for
target reads that do not merge widths. This applies when
`read_interleaving_disabled: true` is set, or on read-only targets with one
flow and effective target ID width 0.

See the [RTL proof scope](formal-sva.md#target-capacity-and-wrap-reads) for
row ownership, read data and write completion.
