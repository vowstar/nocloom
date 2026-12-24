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
the structural check runs and the listed service clause withdraws completion.
Outside means NocLoom accepts the configuration while the hardware wait check
omits part of its behavior.

The cone tests are `dependency_hardware_cone` and
`dependency_hardware_cone_matrix`. They read every example, plus each example
with separate read and write paths where planning accepts it. They also read
`tests/data/dependency_cone`, `tests/data/dependency_matrix` and the shapes of
`tests/run_liveness_formal.py`. Other definitions rely on the local rules below.

| Axis | Values | Rules and exclusions | Status |
| --- | --- | --- | --- |
| Initiator protocols | `axi5`, `ace5_lite`, `axi4`, `axi3`, `axi4_lite`, `apb5`, `apb4`, `apb3`, `ahb_lite`, `ahb5`, `wishbone`, `tl_ul`, `tl_uh` | `M7`, `M8`, `M11`, `M14`, `M17`, `X1`, `X3` | Covered. The cone tests have a network of each protocol |
| Target protocols | `axi5`, `ace5_lite`, `axi4`, `axi3`, `axi4_lite`, `apb5`, `apb4`, `apb3`, `apb2`, `ahb_lite`, `ahb5`, `wishbone`, `tl_ul`, `tl_uh` | `M4`, `M6`, `M18`, `X2`, `X4`, `X5`, `X6` | Covered. The cone tests have a network of each protocol. AXI4-Lite direction and flow changes wait behind target response heads under `M6`. `M4` requires a grant held across reads from an interleaving target with multiple contexts. The generated paths from those targets release their grants at segment boundaries |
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
| Network size | Up to 256 initiators and 256 targets | All graph rules | The cone tests include 64 by 64. Above 4096 possible endpoint pairs, `model` is `null`. The same hardware rules run per hop, output and endpoint |

The dependency matrix includes eight mesh definitions with 16 AXI4 initiators,
16 AXI4 targets and all 256 connected pairs. `mesh_yx_4x4` and
`mesh_mixed_turns_4x4` exercise different turns. Four XY cases isolate
asynchronous crossings, 4- and 8-byte links, pipes and packet splitting.
`mesh_xy_all` combines these features.

`dependency_matrix_transactions` checks concurrent 128-beat reads and writes
in the combined case, including data, IDs and target burst counts.
`dependency_mesh_yx_4x4_transactions` and
`dependency_mesh_mixed_turns_4x4_transactions` run concurrent 32-beat bursts.
All three tests hold selected R and B responses for 64 cycles after valid.

## Outside coverage

NocLoom accepts definitions outside the coverage matrix when their other checks
pass. The items below fall outside the hardware wait contract.

| Item | Reason |
| --- | --- |
| Separate and mixed read/write path exclusions | `X1` to `X3` and `X6` have bounded checks with separate paths. `X4`, `X5` and `X7` use shared-path shapes |
| Join of one undivided stream | A link divided at a shared switch and joined with no stage between carries one stream. So does an undivided link into a target that joins both directions. The graph has no wait of one path for the join grant of the other, because the packets of one stream do not interleave. No liveness shape checks this |
| The unit turn of an initiator with separate paths | A request that takes a unit waits for the turn. A later word of its packet does not. `L10_joined_write` checks this to depth 24 with one initiator and one AXI4-Lite target |
| Unbounded generated-RTL completion | The exclusion shapes run bounded RTL checks. The local proofs below have no depth bound and use component premises |
| External component waits against hardware pools | Declared waits sit in the endpoint view without edges into hardware resource nodes |
| 64-byte and 128-byte links | The cone test networks stop at 32-byte links. The graph rules still run on wider links |
| External component compliance | NocLoom takes declared waits and buffer duties as input and cannot inspect external RTL |
| Multi-network composition | Each check inspects one generated network at a time |

## Exclusions and premises

An exclusion leaves a relation out of the graph when a hardware condition
precludes that wait. A record in `excluded` gives a rule and a subject.
A nonempty `liveness` names a test shape. The table gives each check's scope.
The held-grant cases install the fault in an internal fixture after planning.

| Rule | Omitted wait | Condition | Public check | Control |
| --- | --- | --- | --- | --- |
| `X1` | Response contention at an initiator's final output | At most one target answers the source at a time | Bounded BMC with grants held across reads (`L7_held_prove`, `L7s_held_prove`, depth 24) | `L6_hang` stalls: two targets answer one ID |
| `X2` | Cross-direction contention inside a target | Private read and write guards use their own state. Shared pool and merge waits stay in the graph | Bounded BMC (`L2_read_write`, `L2s_read_write`, depth 24) | `X2_one_way` adds a read-after-write wait at the target. The resulting network still makes progress |
| `X3` | Cross-direction contention inside a source | Private response guards use their own state. Shared return stages stay in the graph | Bounded BMC (`L2_read_write`, `L2s_read_write`, depth 24) | `X3_one_way` stalls when the source holds reads behind open writes and the network keeps a write response behind a read |
| `X4` | Interleaved target queue order | Full AXI outlet with multiple outstanding contexts and ordered reads | `L11_ordered_reads` checks progress to depth 24. `liveness_formal_local_X4` checks RID continuity on both target buses | `L2_hang` stalls with interleaved reads and grants held across reads |
| `X5` | Interleaved target queue order | Full AXI outlet with a single outstanding context | Bounded BMC (`L3_one_burst`, depth 24). Some runs of this shape need more than 24 cycles to finish. `liveness_formal_local_X5` checks single-burst issue on both target buses | `L2_hang` stalls with grants held across reads |
| `X6` | Interleaved target queue order | Other outlets with ordered reads. Multi-context TileLink outlets can interleave and qualify for `M4` when a grant is held | Bounded BMC for the separate AXI4-Lite shape (`L10_joined_write`, depth 24) | `L1_hang` contrasts an interleaving AXI4 target with grants held across reads |
| `X7` | Clock gate wake-up stall | Active traffic keeps gated zones awake | Bounded BMC (`L4_gated_merge`, depth 12) | `X7_broken` stalls: a gate loses its wake-up |

Environment nodes (`F1` to `F6`) state endpoint duties outside the network. See
[endpoint progress rules](timeout-and-progress.md#shared-request-and-response-paths)
and the [Lean transport model](../formal/lean/README.md).

## Combining the local checks

The Lean transport model derives arbitration, downstream, pool and held-grant
waits from a legal step. `covered_ok` checks that each required pair has an
edge or a path. `no_closed_wait` composes any waits with that property. It
applies to any graph size and any state. The rank certificate checks the graph
paths that the coverage argument supplies.

| Hardware rule | How a local wait enters the graph |
| --- | --- |
| `M1` | Each switch output can be held by another input. The prefix and suffix paths preserve those input pairs |
| `M2`, `M3`, `M4` | The selected next hop blocks a head or held grant. A retained grant can also wait for a different destination at the head of an interleaving outlet. Link and join waits follow the packet to its next stage |
| `M6`, `M7`, `M8` | Admission uses pool and ID space. An open write grant can wait for its continuation from the source |
| `M11`, `M14`, `M17`, `M18` | Source staging, active replay descriptors and stored target words can keep a return path or a context occupied. The graph follows the shared state through the relevant heads and joins |
| `M15`, `M16` | A pipe, adapter or crossing can stall its predecessor. The graph splits a link at each stage. Environment waits terminate at the declared service duties |

Only test fixtures add `E0` alternative waits. Generated graphs have no `E0`
edge. The cone tests compare the listed hardware rules with readiness and
state cones in the generated netlist. The four cone-check exceptions are in
[`tests/unit/dependency_graph.cpp`](../tests/unit/dependency_graph.cpp).

When `model` is `null`, the graph still walks every configured route, collects
contention at each output, and adds the same link, join and endpoint waits.
Separate and mixed paths use direction-specific resources at the split
boundaries. Read `model_omitted` for the reason.

The cone tests match graph waits with hardware in both directions. They cover
separate, mixed, multipath and scale networks. They follow each saved target
word into its descriptor and return-stage waits, even if words share a binding.

`DependencyExclusions` uses the transport model's binding invariant for X1
and its coherent-slot invariant for X4 to X6. The binding limits a destination
to one answering input. A coherent input retains its destination while a grant
is held. The configuration and hardware checks establish where those premises
apply.

The X2 and X3 checks inspect lowered AXI4 read guards in shared and separate
networks. They look for write state or inputs in the guard cone. Shared stages
and pools have their own waits. The `--local-gate` option with
`--only '^L4_depth12_weak_prove$'` adds enable, bus-wake and countdown assertions
to the generated target `t0` protocol gate.

The local X4 and X5 tests require an unbounded safety proof and a witness on
each target. X4 checks the ordered target model while two different RIDs are
open. X5 gives the responder room for two reads and checks that the
single-context outlet never issues a second AR before the first RLAST
transfer. Its safety proof allows arbitrary requests and response backpressure
at the network side of each outlet. Both tests reach their witnesses on the
connected network under the fairness assumptions F1 to F4.

The liveness driver accepts `--per-source` to check the handshake bound for
each pending initiator. Every handshake still counts as activity. With
`--one-target`, the L7 held-grant case also checks each source ID table at
issue and checks which targets have open reads from each source.

The rank and rule checks depend on applying these premises to the hardware.
Progress assumes eventual endpoint service and running clocks. Arbitration or
timeout choices can withdraw completion separately.

The importer proves rank and endpoint separation without a model table.
Its `no_closed_wait` theorem takes each local wait's graph path as a premise.
The cone test supplies a separate check for the sampled networks without a
model table.

The `unit_*` dependency tests delete `M1`, `M2`, `M6`, `M17` and `M18` together
from a separate-path network. They also test single-rule deletions and a split
saved-word node. With a model table, deleting a required edge fails at
`covered_ok`. Other controls forge bound or coherent slots, couple a read guard
to a write-side input, or disable a generated gate's wake.

## What acyclicity means

A declared wait can reach a link or an output on the response path that a
[read of several transfers](external-components.md#reads-of-several-transfers)
keeps between transfers.

Ranks in `nocloom_<name>.dependency.json` rise along every edge when
`result.status` is `no_cycle`. No closed chain of modeled waits can form inside
that graph.

`NCL_DEPENDENCY_CYCLE` points to `network.dependency` and describes a possible
closed wait. The notes name the resources, rules and ways to break the cycle.
At most 64 cycle sets receive these notes. The diagnostic does not
establish that traffic can reach the wait. Acyclicity does not establish
transaction completion when `completion.applies` is false or when an external
endpoint violates `F1` to `F6`. It also does not cover wake-up or burst
counting faults outside the graph.
