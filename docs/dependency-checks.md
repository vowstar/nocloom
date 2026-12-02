# Dependency checks

NocLoom checks wait cycles at four scopes during planning. This page states
what each check covers, which configurations belong to the hardware wait
coverage matrix, and what an acyclic graph means.

## Four wait checks

| Check | Scope | Result | Diagnostic or file |
| --- | --- | --- | --- |
| Route link cycles | Link waits inside one request or response graph | Rejects | `NCL_SWITCH_ROUTE_CYCLE`, [route cycle report](network.md#route-cycle-report) |
| Declared component waits | Endpoint wait view with `external_components` and routes | Rejects | `NCL_COMPONENT_WAIT_CYCLE`, [external components](external-components.md#rejected-cycles) |
| Hardware wait graph | Generated arbiters, stages, pools, merges and adapters (`M1` to `M18`, `E0`) | Reports | [Dependency graph](outputs.md#dependency-graph) |
| Planned resource obligations | Clock crossing and internal resource obligations | Rejects | `NCL_RESOURCE_CYCLE`, [diagnostics](diagnostics.md#diagnostics) |

The dependency file splits into two disjoint views with no crossing edges.
The endpoint view holds `endpoint.*` nodes and endpoint rules. The hardware
wait graph holds resource nodes, environment nodes and `M` or `E` rules.

## Coverage matrix

Status terms in the table below have fixed meanings. Covered means the waits
stand in the graph under the listed rules and exclusions. Covered with premise
means acyclicity holds while `completion.applies` stays false for the listed
clause. Outside means NocLoom accepts the configuration while part of the
hardware wait coverage contract omits it.

| Axis | Values | Rules and exclusions | Status |
| --- | --- | --- | --- |
| Initiator protocols | `axi5`, `ace5_lite`, `axi4`, `axi3`, `axi4_lite`, `apb5`, `apb4`, `apb3`, `ahb_lite`, `ahb5`, `wishbone`, `tl_ul`, `tl_uh` | `M7`, `M8`, `M11`, `M14`, `M17`, `X1`, `X3` | Covered |
| Target protocols | `axi5`, `ace5_lite`, `axi4`, `axi3`, `axi4_lite`, `apb5`, `apb4`, `apb3`, `apb2`, `ahb_lite`, `ahb5`, `wishbone`, `tl_ul`, `tl_uh` | `M4`, `M6`, `M18`, `X2`, `X4`, `X5`, `X6` | Covered. AXI4-Lite direction and flow changes wait behind target response heads under `M6` |
| Capacity | Single and multiple outstanding, ID tables, merged contexts | `M6`, `M8`, `M17`, `X1`, `X4`, `X5` | Covered |
| Width | Equal, upsize, downsize, width clamp, 4-byte to 32-byte links | `M11`, `M14`, `M15` | Covered |
| Packet splitting | Pair packet limits, WRAP split | `M3`, `M14`, `M17`, `M18` | Covered |
| Route classes and flows | One class, AxID route classes, per-flow target ports | Endpoint and hardware rules per route | Covered |
| Routes | Automatic, explicit XY, YX, acyclic mixed turns, non-XY paths | All graph rules | Covered |
| Read and write paths | Shared paths, separate paths, mixed links | `X1` (`L7s_single_answer`), `X2` and `X3` (`L2s_read_write`) on separate and mixed paths | Shared paths covered. Separate and mixed paths covered for `X1` to `X3` (bounded checks). `X4` to `X7` outside exclusion coverage |
| Clocks | Single domain, related clocks, asynchronous crossings, dividers | `M15` (`occupancy.crossing`) | Covered |
| Clock gating | Zone gates and endpoint gates | `X7` | Covered with a bounded exclusion check |
| Inserted stages | Link pipes, bypass, stage lists, endpoint pipes | `M15` (`occupancy.pipe`, `occupancy.endpoint_pipe`) | Covered |
| Scheduling | Fixed levels, markers, shapers, `fixed_priority` | `M1` to `M3`, unmet `arb_fair` | Covered with premise |
| Timeouts | `on_expiry: error`, `on_expiry: report` | `M6`, unmet `answer` and `pool_fair` for `report` | Covered. `report` covered with premise except on TL-UH and multi-context TL-UL targets |
| Error logs | Loggers, chains and register banks | `logger.*` nodes, `F5`, `F6` | Covered |
| External components | Declared endpoint waits and response buffers | `external_wait` in endpoint view | Covered in endpoint view. Hardware-level link outside |
| Network size | 1 by 1 to 64 by 64 with model table, up to 256 by 256 without | All graph rules | Covered. Networks above 4096 endpoint pairs omit `model` |

## Outside coverage

NocLoom accepts definitions outside the coverage matrix when their other checks
pass. The items below fall outside the hardware wait contract.

| Item | Reason |
| --- | --- |
| Separate and mixed read/write path exclusions | `X1` to `X3` use bounded `L2s_read_write` and `L7s_single_answer` checks. `X4` to `X7` omit a separate-path liveness shape |
| Unbounded exclusion proofs (`X1` to `X7`) | Public SymbiYosys `prove` mode does not converge on the exclusion shapes. Every exclusion shape stays bounded in public checks |
| External component waits against hardware pools | Declared waits sit in the endpoint view without edges into hardware resource nodes |
| External component compliance | NocLoom takes declared waits and buffer duties as input and cannot inspect external RTL |
| Multi-network composition | Each check inspects one generated network at a time |

## Exclusions and premises

An exclusion leaves a relation out of the graph when hardware structure makes
that wait impossible. The `excluded` list of the dependency file records every
applied exclusion, its subject and its liveness shape. Each exclusion from `X1`
to `X7` also has a faulted check in `tests/run_liveness_formal.py` that breaks
its condition and expects a SymbiYosys counterexample.

| Rule | Omitted wait | Condition | Public check |
| --- | --- | --- | --- |
| `X1` | Response contention at an initiator's final output | At most one target answers the source at a time | Bounded BMC (`L7_single_answer`, `L7s_single_answer`, depth 24) |
| `X2` | Cross-direction contention inside a target | Target handles both reads and writes without blocking one behind the other | Bounded BMC (`L2_read_write`, `L2s_read_write`, depth 24) |
| `X3` | Cross-direction contention inside a source | Source separates read and write return progress | Bounded BMC (`L2_read_write`, `L2s_read_write`, depth 24) |
| `X4` | Interleaved target queue order | Multi-outstanding AXI target without read interleaving | Bounded BMC (`L8_merged_contexts`, depth 18) |
| `X5` | Interleaved target queue order | Single-outstanding AXI target | Bounded BMC (`L3_one_burst`, depth 24) |
| `X6` | Interleaved target queue order | Non-AXI target with ordered single-stream read responses | Bounded BMC (`L1_plain`, depth 24) |
| `X7` | Clock gate wake-up stall | Active traffic keeps gated zones awake | Bounded BMC (`L4_gated_merge`, depth 12) |

Environment nodes (`F1` to `F6`) state endpoint duties outside the network. See
[endpoint progress rules](timeout-and-progress.md#shared-request-and-response-paths)
and the [Lean transport model](../formal/lean/README.md).

## What acyclicity means

Ranks in `nocloom_<name>.dependency.json` rise along every edge when
`result.status` is `no_cycle`. No closed chain of modeled waits can form inside
that graph.

A cycle in `result.findings` names a possible closed wait. It does not show
that a traffic pattern reaches that state. Acyclicity does not establish
transaction completion when `completion.applies` is false or when an external
endpoint violates `F1` to `F6`. It also does not cover wake-up or burst
counting faults outside the graph.
