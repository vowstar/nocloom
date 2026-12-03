# Clock crossings

Clock crossings connect endpoints and switches in different
[clock domains](clocks-and-resets.md#domains). Use `--cdc-constraints` to
generate the [SDC and preserve list](timing-constraints.md#cdc-constraints).

## Asynchronous crossings

A crossing override contains `from_domain`, `to_domain`, optional `kind` and
its options. The default `kind` is `async`. An override applies to every
crossing in that direction between those two domains.

| Option | Contract |
| --- | --- |
| `depth` | Explicit FIFO depth, 2 to 22 |
| `synchronizer_stages` | 2 to 10. Inherits the top-level configuration, otherwise 2 |
| `reset_handshake` | Reset coordination. Defaults on when the network has several reset ports |

The 2 to 10 stage range matches the `DEST_SYNC_FF` range of AMD Xilinx
`XPM_CDC` synchronizers (UG953, UG974). The default is the two flip-flop
synchronizer, the most common one (Cummings, SNUG San Jose 2001). A fast clock
or a low supply voltage can need more stages (Ginosar, IEEE Design and Test,
2011).

When either period is unknown, the fallback depth is 6 for `n` from 2 to 4 and
`2n + 2` for `n` from 5 to 10. For `n` equal to 3 or 4, full throughput at
equal clocks requires declared periods or an explicit depth of 8 or 10. The
fallback keeps 6 slots there to save area. At equal aligned clocks it then
moves 6 words per 8 cycles for `n = 3` and 6 words per 10 cycles for `n = 4`.
The map records the depth and its origin.

A stopped domain retains buffered words. The reset handshake blocks traffic
until both sides finish their reset exchange. A cut packet still needs common
reset.

## Related clocks

Related crossings require one explicit root and one common reset port. Their
endpoints cannot have an enable port.

| `kind` | Options and behavior |
| --- | --- |
| `related` | Buffered credit crossing. `depth` is 2 to 4 |
| `related` with `fast: true` | Removes both local return registers. Requires an explicit `depth: 2`, which then gives full rate |
| `edge_aligned` | Common-edge transfer. `slow_pipeline` defaults to `true` |

If either period is unknown, the `related` depth defaults to 3. The map records
`full_rate_min_clock_ratio: 2` on fallback related cuts to show that full rate
at equal clocks requires declared periods or depth 4. An `edge_aligned`
crossing holds a transfer from the slow edge until the receiving edge accepts
it.

The default slow-side pipe has two slots. It registers the valid, data and
ready signals on the slow side. `slow_pipeline: false` removes the two slots
and adds one state bit at a slow receiver.

## Depth formulas

For an asynchronous crossing, let `Ta` and `Tb` be the sender and receiver
periods, and `n` the synchronizer stage count. Updating the write count takes
one sender cycle, `n` receiver synchronizer cycles and one read-side cycle.
Returning the read count takes one receiver cycle and `n` sender cycles.

The full credit turnaround is `(n + 1) * (Ta + Tb)`. Dividing by the slower
period `max(Ta, Tb)` and rounding up gives the default depth
`ceil((n + 1) * (Ta + Tb) / max(Ta, Tb))`. At equal aligned clocks this reaches
`2n + 2` slots, up to 22 for `n = 10`. A smaller depth `D` transfers `D` words
per `2n + 2` cycles in that case.

With both periods known, the calculated depth supports one word per slower-clock
cycle. The receive register adds
one receiver cycle.

A `related` crossing uses static common-root timing with one local return
register per direction instead of an `n`-stage synchronizer. Setting `n = 1` in
the same turnaround loop gives `ceil(2 * (Ta + Tb) / max(Ta, Tb))`, which is 4
at equal clocks and 3 for ratios of 2 or more. Setting `fast: true` removes
both local return registers and drops the turnaround to 2 slots.

The clocked map lists each emitted register's reset signal and value when it
has a reset. `async_reset` is true only for an asynchronous reset.
`physical_status: OPEN` leaves physical timing to the integrator. The `cuts`
list gives
the crossings present in this design.

## Crossing validation and cells

A period on a domain without a root needs a crossing. Unused crossing overrides
and synchronizer settings are rejected. Same-domain and duplicate directed
overrides are rejected.

An `async` override must set `depth`, `synchronizer_stages` or
`reset_handshake`. For `related` and `edge_aligned`, `kind` alone is
sufficient. Each kind takes its own options. A single-reset network rejects
`reset_handshake: true`.

For `edge_aligned`, one domain must be an edge ancestor of the other.
Intermediate domains can select edges with an enable port. A ratio of one still
uses the adapter. Time related paths and apply the map's obligations for fast
returned counts.

A single flip-flop binding (`cells.synchronizer.stages: 1`) chains to any
crossing stage count from 2 to 10. An integrated synchronizer cell binding
has 2 to 10 stages and must match every chain in the network. See
[technology cells](technology-cells.md#technology-bindings).
