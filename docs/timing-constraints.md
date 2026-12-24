# CDC timing constraints

## CDC constraints

Request this output with `--cdc-constraints`. It requires a clocked network
with at least one crossing. Otherwise `validate` and `generate` report
`NCL_UNSUPPORTED_BACKEND`.

The files describe crossing paths, synchronizer stages, slot-read delays and
related-clock transfer windows. Before reading the SDC, define one clock per
domain, named after that domain. Define a divided domain as a generated clock
with that name. Use nanoseconds. If an exception uses
`nocloom_period_<domain>` and the file gives no value, set it before reading
the SDC.

For asynchronous bounds, multiply the physical input period by the ratios of
dividers that always divide. A qualified level or a divider that can open
contributes a ratio of one. For an independent divider with a declared nominal
period, divide that value by its ratio to get the input period. When the input
period is unknown, supply the shortest possible period for each required domain.
The SDC timing bounds exclude [edge spacing promises](clocks-and-resets.md#domains).

If a related path has an unknown root period, set
`nocloom_root_period_<root>` to the input period in ns.

Supply technology constraints separately.

## CDC path obligations

The generated file uses SDC 2.1 without tool-specific attributes. It expects
register cells named from the emitted register plus `_reg`, with vector-bit
suffixes. Synchronizers use wrapper stage paths or bound library instance paths
listed in the map. If synthesis changes these names, preserve the binding or
adapt the constraints to the surviving cells. Check that each source pattern
matches its intended registers after synthesis and that the timing report
shows both delay bounds to the intended receiving clock.

| Asynchronous crossing path | Maximum delay |
| --- | --- |
| Write or read Gray count to first opposite synchronizer stage | Smaller of sender and receiver periods |
| Inherited level sender to first opposite synchronizer stage | Smaller of sender and receiver periods |
| Inherited level slots to receiving registers | Receiver period times synchronizer stage count |
| Payload slots to receive register | Receiver period times synchronizer stage count |
| Reset-handshake bit to opposite side | Period of the driving side |

Each path also receives minimum delay zero, ignoring clock latency. Gray
bit-to-bit skew must stay below both clock periods. Payload must settle within
write-count synchronization latency. Reset-release chains have no exception.
Check recovery and removal at their final stage.

For an asynchronous FIFO that carries inherited levels, the map lists
`inherited_level.send`, the receiving stages in `inherited_level.sync` and
the three-bit registers in `inherited_level.slots` under `network.cdc.cuts`.
The record is absent when no emitted logic uses the level.
The sender registers a thermometer code. The shorter period limits the
spread of bit arrivals to one source interval and one receiving interval.
Individual bits can still arrive on different edges. Check synchronizer
resolution time and account for clock uncertainty and skew between bits.

A write updates the payload, slot level and Gray write count together. If the
first stage captures the new count on edge 1, stage `n` publishes it on
edge `n`. The receiver can first capture a result using that slot on edge
`n + 1`. Both slot paths have at least `n` receiving periods if clock
arrivals are balanced within each domain.

The SDC uses `-ignore_clock_latency`. For each payload and level slot,
let `S` be the slot launch clock arrival minus the write count launch
clock arrival. Let `R` be the clock arrival at the first write count
synchronizer stage minus that at the receiving register. Let `M` be the
guaranteed minimum time from count launch to the earliest possible first
capture. Use zero if this margin is unknown. Subtract
`max(0, S + R - M)` from the `n`-period maximum delay for each path.

Check the synthesized paths from each slot to the receiving
registers. While a slot is unpublished or inactive, changes in its data or
level must stay masked, including through the comparator and arbiter.
Check for glitches at the receiving registers during the sampling window.

For a crossing with `reset_handshake`, the SDC records the required reset hold
durations in comments.

For known periods, the generator writes each upper bound as a decimal
number of nanoseconds rounded down to femtosecond precision.
The generator writes a period below one femtosecond as zero, and such a
definition has no practical use.
At 4294967296 ns, binary doubles are about one femtosecond apart.
Above this value, the generator rounds down to whole nanoseconds that a
binary double can represent exactly.

A mixed bound uses a known period and a supplied period.
For a mixed bound, the generator rounds the known period down when conversion
to a binary double increases it.

Asynchronous groups use `-allow_paths` so crossing paths remain timed. Do not
apply another asynchronous clock group without `-allow_paths` to these paths,
because it disables these delay exceptions. Related crossings stay timed rather
than grouped as asynchronous. Fast returned-count paths retain the additional
map obligation.

For fixed divisions with the same release phase, the related-path bound is
`T * gcd(R_sender, R_receiver)`. Edge times differ by integer combinations of
the two periods. Their greatest common divisor is the smallest positive such
difference.

An enable port, forced-open divider or different reset release can change the
spacing. Use `T * R_common` in this case. `R_common` is the ratio product through
the closest shared ancestor whose entire path from the root is fixed. Both
domains select edges from that ancestor. If there is no such domain, use the
physical root with `R_common = 1`. Test, ungate and synchronous reset can open
a divider.

A related log handover uses one physical root period as its maximum delay.
Its probe runs on every root edge even when a divider or enable selects fewer
edges. The generator rounds the bound down if conversion to a binary double
increases it. The SDC selects data and asynchronous reset pins separately
along the handover paths. A synchronous reset enters the data path.

The SDC creates no clocks, clock uncertainty, I/O delays or reset networks.

Apply the preserve list during synthesis. Disable merging and removal of
synchronizers, Gray counts, inherited level senders and handshake announce
registers. Disable boundary optimization for synchronizers. Keep equivalent
handshake registers separate.

The RTL has one synthesis attribute: `ASYNC_REG = "TRUE"` on the stage register
of the behavioral synchronizer model. The top module and the wrappers of bound
cells have no attributes.
