# Technology cells

## Technology bindings

`cells.clock_gate` binds a positive-edge clock gate.

| Field | Meaning |
| --- | --- |
| `module` | Library module name |
| `clock` | Input clock pin |
| `enable` | Active-high enable pin |
| `test` | Optional test pin. Without it, enable receives enable OR test |
| `output` | Gated clock pin |
| `tie` | Map of extra input pins to Boolean constants |

`cells.synchronizer` binds a flip-flop or integrated synchronizer.

| Field | Meaning |
| --- | --- |
| `module` | Library module name |
| `stages` | 1 for a flip-flop chained to 2 to 10 stages, or 2 to 10 for an integrated chain |
| `clock`, `data`, `reset`, `output` | Pin names |
| `reset_active` | Required reset polarity: `low` or `high` |
| `tie` | Map of extra input pins to Boolean constants |

An integrated chain takes the same 2 to 10 stages as a crossing.
Every chain, including two-stage reset release, must match an integrated cell
stage count (`NCL_CDC_STAGES_UNSUPPORTED`). A cell of 3 or more stages
therefore needs `reset_synchronizer: false` in every domain. A network with
chains of different lengths uses a single flip-flop binding (`stages: 1`) or
the behavioral wrapper.
The reset pin must clear the cell to zero. With synchronous register reset, the
bound cell must clear synchronously.

NocLoom does not inspect the technology library to check these properties.
Unbound wrappers contain behavioral models.

Modules and pins use legal identifiers without reserved prefixes. Bindings
use distinct modules, and each binding serves at least one instance. Pin roles
and `tie` entries use distinct pins. Tie values are 0 or 1. Unlisted input pins
stay unconnected.

The behavioral model of each bound cell is in `<module>.v`, next to the
generated files. These pin names give `NCL_NAME_OUTPUT_COLLISION`:

| Cell | Rejected pin name |
| --- | --- |
| Clock gate | `latched` |
| Synchronizer | `stage` |

Module names that differ only in letter case are distinct modules and files.
See [letter case in file names](cli.md#letter-case-in-file-names).

## Gate behavior

Gating changes no endpoint cycle. Holding test high gives the same port
behavior. The gate stays open through the second edge after its region becomes
idle without incoming work. Reset holds it open through the first edge after
release.

Synchronizers, reset-release state and exclusive replacement state use the
domain clock. A switch with no registers needs no gate.

Test and reset ports have no owning clock in the port map. Use
[map bindings](map-fields.md#clocks-cells-and-logs) for physical constraints,
placement and reliability checks.

## Wrapper interfaces

The gate wrapper is `nocloom_clock_gate`, with `clock_in`, `enable`, `test` and
`clock_out`. Its active-high enable and test are latched while the clock is low,
preserving whole high phases. The synchronizer wrapper takes `clock`, `reset_n`,
`d`, `q` and the stage-count parameter `STAGES`. Synchronous reset uses
`nocloom_synchronizer_sync_reset`.

A flip-flop binding is chained through `u_stage[k].u_cell`, with stage zero
nearest the input. An integrated binding uses `u_cell`. Instance paths come from
the map. The bundle marks unbound models as `cell_model`, bound wrappers as
`cell_wrapper`, and bound-cell models as `library_cell_model`.

Wrappers precede the top module. `library_cell_models` stays outside synthesis
and simulation source lists. For simulation, add either those models or your
library models. For synthesis, use the technology library.
