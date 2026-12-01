# AXI5 atomic transactions

AXI5 atomic transactions follow the AMBA AXI Protocol Specification, IHI 0022
Issue L, section A6.4. An initiator sends an atomic transaction on AW and W
using the six-bit `AWATOP` signal. The transaction returns B, and returns R
when its class produces the old memory value.

## Configuration

| Field | Endpoint | Values | Default |
| --- | --- | --- | --- |
| `axi5.atomic` | `axi5` or `ace5_lite` initiator | Boolean | `false` |
| `atomic` | Target | `none`, `target`, `network` | `none` |
| `axi5.atomic` | `axi5` or `ace5_lite` target | Boolean | Follows `atomic` |

Setting `axi5.atomic: true` on an initiator adds `AWATOP[5:0]` to its AW port.
The initiator must have `access: read_write`, or validation fails with
`NCL_AXI5_PROPERTIES`.

| Target `atomic` mode | Allowed target protocols | Target port | Behavior |
| --- | --- | --- | --- |
| `none` | Any | No `AWATOP` | Atomic transactions return SLVERR locally with no target access |
| `target` | `axi5`, `ace5_lite` | `AWATOP[5:0]` | The target adapter passes the atomic transaction natively on `AWATOP` |
| `target` | `tl_uh` | ArithmeticData and LogicalData | The target adapter sends one [TileLink atomic message](tilelink-uh-targets.md#atomic-messages) |
| `network` | `axi5`, `ace5_lite`, `axi4`, `axi3` | No `AWATOP` | For Normal memory, the target adapter runs a read, compute and write sequence on ordinary AXI channels |

Targets with `atomic: target` or `atomic: network` require `access: read_write`.
Invalid modes, unsupported protocols and other `access` values give
`NCL_TARGET_ATOMIC`. An explicit `targets[].axi5.atomic` that disagrees with
`atomic: target` gives `NCL_AXI5_PROPERTIES`. A network with atomic transactions
cannot have memory tagging (`NCL_AXI5_ATOMIC_TAGS`), untranslated `v2` to `v4`
(`NCL_AXI5_ATOMIC_UNTRANSLATED`) or three-bit ACE5-Lite response properties
(`NCL_AXI5_ATOMIC_RESPONSES`).

See [axi5_atomic.yaml](../examples/axi5_atomic.yaml) for a complete definition
with `target` and `network` atomic modes.

A TL-UH initiator with `atomic: true` sends ArithmeticData and LogicalData as
atomic transactions. See the
[message table](tilelink-uh-initiators.md#atomic-messages).

## Supported classes and local answers

The initiator decodes `AWATOP[5:0]` (Issue L, tables A6.8 and A6.9).

| Class | `AWATOP[5:0]` | Outbound size (bytes) | Responses |
| --- | --- | --- | --- |
| AtomicStore | `0x10` to `0x1f` | 1, 2, 4 or 8 | B |
| AtomicLoad | `0x20` to `0x2f` | 1, 2, 4 or 8 | R and B |
| AtomicSwap | `0x30` | 1, 2, 4 or 8 | R and B |
| AtomicCompare | `0x31` | 2, 4, 8, 16 or 32 | R (half outbound size) and B |

AtomicStore and AtomicLoad support all eight operations of table A6.6 (ADD,
CLR, EOR, SET, SMAX, SMIN, UMAX and UMIN) in little-endian and big-endian form.
For CLR, EOR and SET, little-endian and big-endian opcodes give the same result.
AtomicSwap (`0x30`) and AtomicCompare (`0x31`) have no endianness bit and use
raw byte order. Codes `0x38` and `0x39` are reserved.

The atomic container is the aligned address block of the transaction's outbound
size. The initiator applies the checks below before admitting the transaction.
The requester must assert WSTRB for every byte inside the atomic container and
deassert it for every byte outside it, as required by section A6.4.3.
A failed check completes the transaction locally with SLVERR on B. For an
operation that returns read data, R carries zero data and SLVERR.

| Check | Requirement |
| --- | --- |
| `AWATOP` value | Must be `0x00`, `0x10` to `0x1f`, `0x20` to `0x2f`, `0x30` or `0x31` |
| `AWLOCK` | Must be zero |
| `AWSNOOP` | Must be zero when present |
| Beat count and width | Beat count must be 1, 2, 4 or 8. Beat size cannot exceed the initiator data width. Multi-beat atomic transactions must use the full initiator data width |
| Outbound size | Must be 1, 2, 4 or 8 bytes for Store, Load and Swap, or 2, 4, 8, 16 or 32 bytes for Compare |
| Address alignment | Aligned to outbound size for Store, Load and Swap, or to half of outbound size for Compare |
| Burst type | Store, Load, Swap and AtomicCompare starting in the lower half of its container require INCR (`01`). AtomicCompare starting in the upper half requires WRAP (`10`). FIXED (`00`) and reserved (`11`) are refused |
| Packet and window limit | The full atomic container must stay in one target mapping and within the pair packet and boundary limits |
| Target mode | Target `atomic` must be `target` or `network` |
| TL-UH target | No AtomicCompare and no big-endian SMIN, SMAX, UMIN, UMAX or ADD |

A legal atomic transaction to an unmapped 4 KiB page returns DECERR locally on
B and on every expected R beat. That holds even when `default_target` is set.
With `slverr_only: true`, those responses return SLVERR. An unmapped address
inside a partially mapped 4 KiB page returns SLVERR.

## Width conversion and packet rules

An atomic transaction never splits into multiple packets. Width adapters keep
the full atomic container intact and never merge beats across atomic boundaries.

For `atomic: target`, the target adapter regenerates the legal `AWBURST`,
`AWSIZE`, `AWLEN` and `AWADDR` for the target data width. Narrowing a wide
single-beat Compare produces a multi-beat INCR or WRAP transfer on the target.
Widening a multi-beat atomic transaction packs it into fewer beats.
An AXI5 or ACE5-Lite target can transfer B and R in the same cycle or in
either order. The adapter keeps each response pending until it can forward it.

## Capacity and ID ordering

An atomic transaction takes one `max_outstanding` capacity entry and releases
it after both B and R (when returned) complete. While in flight, a
data-returning atomic transaction holds one write tracker slot and one read
tracker slot at the initiator and at an `atomic: target` adapter. A TL-UH
target holds one packet context. See
[initiator capacity](transactions.md#initiator-capacity) and
[target capacity](transactions.md#target-capacity).

ID uniqueness follows Issue L, section A6.4.4. The network does not stall on
colliding IDs at the initiator.

| Atomic class | Active ID requirement on the initiator port |
| --- | --- |
| AtomicStore | `AWID` must differ from every active write ID. Ordinary reads with the same ID can run at the same time in both `atomic: target` and `atomic: network` modes |
| AtomicLoad, AtomicSwap, AtomicCompare | `AWID` must differ from every active read and write ID |

For data-returning atomic transactions, `RIDUNQ` echoes `AWIDUNQ` and `RLOOP`
echoes `AWLOOP` (zero when `write_loop_width` is 0). `RTRACE` ORs `AWTRACE`
when trace ports are enabled.

## Network engine (`atomic: network`)

In `atomic: network` mode, the target adapter holds new upstream writes and
drains in-flight writes to the target. It reads the addressed operand on AR and
R, then computes the new value. It writes the result on AW and W, then returns
R (when required) and B.

| Engine rule | Behavior |
| --- | --- |
| Device memory (`AWCACHE[1]` is 0) | Returns SLVERR on B and zero data with SLVERR on R when required. Device atomics use `atomic: target` to reach a target that supports atomic transactions |
| Compare mismatch | Skips the target write phase, returns the read value on R and OKAY on B |
| Target read error | Skips the target write phase, returns zero data with the target error (SLVERR or DECERR) on R (if expected) and the same error on B |
| Target write error | Returns zero data with the target error (SLVERR or DECERR) on R (if expected) and the same error on B (Issue L, section A6.4.8) |
| Target timeout (`on_expiry: error`) | Stops issuing target reads and writes after expiry until common reset. Completes queued and later atomic transactions with zero data and SLVERR on R (if expected) and SLVERR on B, and discards late target B responses |
| Target timeout (`on_expiry: report`) | Stops returning target responses after expiry until common reset, so queued atomic transactions stay blocked with no target access and no response |
| Data sidebands and `BUSER` | Drives zero on target `WUSER`, `WPOISON` and `WTRACE`, and returns zero for `RUSER` data bits, `RPOISON`, target `RTRACE` and target `BTRACE`. When the write phase is skipped, `BUSER` returns zero |
| Visibility | Only writes through the NocLoom network are serialized with the engine. Targets with a second write path outside the network require `atomic: target` |

When `slverr_only: true` is set on the initiator, DECERR responses from the
engine map to SLVERR on both R and B.

## Constraints and other features

| Feature | Rule with atomic transactions |
| --- | --- |
| [Target IDs](transactions.md#target-identifiers) | An AXI target with `atomic: target` requires `fields` IDs wide enough for flow, source route class and initiator ID. `folded`, `pooled` or too-narrow IDs give `NCL_TARGET_ID_POLICY` (or `NCL_AXI4_EXCHANGE_ID_WIDTH` if narrower than flow and exclusive owner bits). `atomic: network` accepts `fields`, `folded` and `pooled` IDs |
| [Separate or mixed paths](read-write-paths.md#unsupported-options) | An atomic initiator reaching an atomic target gives `NCL_READ_WRITE_PATHS` in `separate` or `mixed` networks |
| [Interface checks](axi5-interface-checks.md) | `interface_check: all` adds `AWCTLCHK3` covering `AWATOP` on ports that expose `AWATOP` |
| [Exclusive access](exclusive-access.md#interaction-with-atomic-transactions) | Clears overlapping network-monitor reservations on target write |
| [Error logging](error-logging.md#supported-networks) | Observed targets reject atomic support |
| [Read response interleaving](read-responses.md) | Targets with `atomic: target` or `atomic: network` reject `read_interleaving_disabled` and `read_block_words` with `NCL_TARGET_READ_INTERLEAVE` |
