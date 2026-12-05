# Dependency checks

NocLoom checks wait cycles at four scopes during planning. This page states
what each check covers, which configurations belong to the hardware wait
coverage matrix, and what an acyclic graph means.

## Four wait checks

| Check | Scope | Result | Diagnostic or file |
| --- | --- | --- | --- |
| Route link cycles | Link waits inside one request or response graph | Rejects | `NCL_SWITCH_ROUTE_CYCLE`, [route cycle report](network.md#route-cycle-report) |
| Declared component waits | Endpoint wait view with `external_components` and routes | Rejects | `NCL_COMPONENT_WAIT_CYCLE`, [external components](external-components.md#rejected-cycles) |
| Hardware wait graph | Generated arbiters, stages, pools, merges and adapters (`M1` to `M18`) | Rejects | `NCL_DEPENDENCY_CYCLE`, [dependency graph](outputs.md#dependency-graph) |
| Planned resource obligations | Clock crossing and internal resource obligations | Rejects | `NCL_RESOURCE_CYCLE`, [diagnostics](diagnostics.md#diagnostics) |

The dependency file splits into two disjoint views with no crossing edges.
The endpoint view holds `endpoint.*` nodes and endpoint rules. The hardware
wait graph holds resource nodes and environment nodes connected by `M` rules.

## Coverage matrix

Status terms in the table below have fixed meanings. Covered means the waits
stand in the graph under the listed rules and exclusions. The cone tests also
compare the graph with generated logic of that kind. Covered with premise means
acyclicity holds while `completion.applies` stays false for the listed clause.
Outside means NocLoom accepts the configuration while part of the hardware wait
coverage contract omits it.

The cone tests are `dependency_hardware_cone` and
`dependency_hardware_cone_matrix`. They read every example, plus each example
with separate read and write paths where planning accepts it. They also read
`tests/data/dependency_cone`, `tests/data/dependency_matrix` and the shapes of
`tests/run_liveness_formal.py`. A configuration that none of these networks has
is compared with nothing.

| Axis | Values | Rules and exclusions | Status |
| --- | --- | --- | --- |
| Initiator protocols | `axi5`, `ace5_lite`, `axi4`, `axi3`, `axi4_lite`, `apb5`, `apb4`, `apb3`, `ahb_lite`, `ahb5`, `wishbone`, `tl_ul`, `tl_uh` | `M7`, `M8`, `M11`, `M14`, `M17`, `X1`, `X3` | Covered. The cone tests have a network of each protocol |
| Target protocols | `axi5`, `ace5_lite`, `axi4`, `axi3`, `axi4_lite`, `apb5`, `apb4`, `apb3`, `apb2`, `ahb_lite`, `ahb5`, `wishbone`, `tl_ul`, `tl_uh` | `M4`, `M6`, `M18`, `X2`, `X4`, `X5`, `X6` | Covered. The cone tests have a network of each protocol. AXI4-Lite direction and flow changes wait behind target response heads under `M6`. `M4` stands only in a graph with grants held across reads, which no generated network has |
| Capacity | Single and multiple outstanding, ID tables, merged contexts | `M6`, `M8`, `M17`, `X1`, `X4`, `X5` | Covered |
| Width | Equal, upsize, downsize, width clamp, 4-byte to 32-byte links | `M11`, `M14`, `M15` | Covered |
| Packet splitting | Pair packet limits, WRAP split | `M3`, `M14`, `M17`, `M18` | Covered |
| Route classes and flows | One class, AxID route classes, per-flow target ports | Endpoint and hardware rules per route | Covered |
| Routes | Automatic, explicit XY, YX, acyclic mixed turns, non-XY paths | All graph rules | Covered |
| Read and write paths | Shared paths, separate paths, mixed links | All graph rules. `X1`, `X2`, `X3` and `X6` have a liveness shape with separate paths | Shared and separate paths covered. Mixed links covered apart from the join of one undivided stream, see [outside coverage](#outside-coverage) |
| Clocks | Single domain, related clocks, asynchronous crossings, dividers | `M15` (`occupancy.crossing`) | Covered |
| Clock gating | Zone gates and endpoint gates | `X7` | Covered with a bounded exclusion check |
| Inserted stages | Link pipes, bypass, stage lists, endpoint pipes | `M15` (`occupancy.pipe`, `occupancy.endpoint_pipe`) | Covered, with the `packets` pipe of an initiator on shared and on separate paths |
| Scheduling | Fixed levels, markers, shapers, `fixed_priority` | `M1` to `M3`, unmet `arb_fair` | Covered with premise |
| Timeouts | `on_expiry: error`, `on_expiry: report` | `M6`, unmet `answer` and `pool_fair` for `report` | Covered. `report` covered with premise except on TL-UH and multi-context TL-UL targets |
| Error logs | Loggers, chains and register banks | `logger.*` nodes, `F5`, `F6` | Covered |
| External components | Declared endpoint waits and response buffers | `external_wait` in endpoint view | Covered in endpoint view. Hardware-level link outside |
| Network size | 1 by 1 to 64 by 64 with model table, up to 256 by 256 without | All graph rules | Covered up to 64 by 64. A larger network gets the same rules for each hop, output and endpoint, and the cone tests have none. Networks above 4096 endpoint pairs omit `model` |

## Outside coverage

NocLoom accepts definitions outside the coverage matrix when their other checks
pass. The items below fall outside the hardware wait contract.

| Item | Reason |
| --- | --- |
| Separate and mixed read/write path exclusions | `X1` to `X3` and `X6` use bounded checks of shapes with separate paths. `X4`, `X5` and `X7` use shared-path shapes |
| Join of one undivided stream | A link divided at a shared switch and joined with no stage between carries one stream. So does an undivided link into a target that joins both directions. The graph has no wait of one path for the join grant of the other, because the packets of one stream do not interleave. No liveness shape checks this |
| The unit turn of an initiator with separate paths | A request that takes a unit waits for the turn. A later word of its packet does not. `L10_joined_write` checks this to depth 24 with one initiator and one AXI4-Lite target |
| Unbounded exclusion checks (`X1` to `X7`) | Public SymbiYosys `prove` mode does not converge on the eight exclusion shapes. Every exclusion shape stays bounded in public checks |
| External component waits against hardware pools | Declared waits sit in the endpoint view without edges into hardware resource nodes |
| External component compliance | NocLoom takes declared waits and buffer duties as input and cannot inspect external RTL |
| Multi-network composition | Each check inspects one generated network at a time |

## Exclusions and premises

An exclusion leaves a relation out of the graph when hardware structure makes
that wait impossible. The `excluded` list of the dependency file records every
applied exclusion, its subject and its liveness shape. The public check column
names the liveness shape whose own dependency file applies the exclusion. The
control column names the case of `tests/run_liveness_formal.py` that breaks the
condition. Only `X3_one_way` and `X7_broken` stall without the held-grant
fault. The controls of `X1`, `X4`, `X5` and `X6` reuse held-grant hang cases.

| Rule | Omitted wait | Condition | Public check | Control |
| --- | --- | --- | --- | --- |
| `X1` | Response contention at an initiator's final output | At most one target answers the source at a time | Bounded BMC with grants held across reads (`L7_held_prove`, `L7s_held_prove`, depth 24) | `L6_hang` stalls: two targets answer one ID |
| `X2` | Cross-direction contention inside a target | Target handles both reads and writes without blocking one behind the other | Bounded BMC (`L2_read_write`, `L2s_read_write`, depth 24) | `X2_one_way` keeps progress when a target holds reads behind its open writes. No network wait leads from a write back to a read |
| `X3` | Cross-direction contention inside a source | Source separates read and write return progress | Bounded BMC (`L2_read_write`, `L2s_read_write`, depth 24) | `X3_one_way` stalls: the source holds reads behind its open writes, and the network keeps a write response behind a read |
| `X4` | Interleaved target queue order | Multi-outstanding AXI target without read interleaving | `L11_ordered_reads` checks two ordered targets to depth 24 | `L2_hang` stalls with grants held across reads |
| `X5` | Interleaved target queue order | Single-outstanding AXI target | Bounded BMC (`L3_one_burst`, depth 24) | `L2_hang` stalls with grants held across reads |
| `X6` | Interleaved target queue order | Non-AXI target with ordered single-stream read responses | Bounded BMC (`L10_joined_write`, depth 24) | `L1_hang` stalls with grants held across reads |
| `X7` | Clock gate wake-up stall | Active traffic keeps gated zones awake | Bounded BMC (`L4_gated_merge`, depth 12) | `X7_broken` stalls: a gate loses its wake-up |

Environment nodes (`F1` to `F6`) state endpoint duties outside the network. See
[endpoint progress rules](timeout-and-progress.md#shared-request-and-response-paths)
and the [Lean transport model](../formal/lean/README.md).

## What acyclicity means

Ranks in `nocloom_<name>.dependency.json` rise along every edge when
`result.status` is `no_cycle`. No closed chain of modeled waits can form inside
that graph.

`NCL_DEPENDENCY_CYCLE` points to `network.dependency` and describes a possible
closed wait. The notes name the resources, rules and ways to break
the cycle. At most 64 cycle sets receive these notes. The diagnostic does not
establish that traffic can reach the wait. Acyclicity does not establish
transaction completion when `completion.applies` is false or when an external
endpoint violates `F1` to `F6`. It also does not cover wake-up or burst
counting faults outside the graph.
