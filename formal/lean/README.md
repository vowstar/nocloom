# Lean transport model

The Lean transport model checks dependency ranks to exclude wait cycles.
Lean also checks generated Verilog against its netlist and proves AXI4 port
properties on selected fixtures. `lean-toolchain` pins Lean.

For graphs above 3000 distinct edges, rank and rule checks use `native_decide`
by default. The kernel trusts compiled results and checks their consequences.
See [Trust and instances](#trust-and-instances) and
[Fair and generated Verilog](#fair-and-generated-verilog) for the premises.

## What is checked

| Claim | Object | Check | Limit |
| --- | --- | --- | --- |
| On a legal run that satisfies `Fair`, every live transaction ends and its words leave the network | The model built from the model table of one dependency file | `Wormhole.checked_transaction_completes` and `Wormhole.checked_transaction_delivered`, test `formal_lean` | The file must pass the rule check |
| Every reachable state has a legal run through it that satisfies `Fair` on every suffix | The Wormhole model | `Wormhole.serviceContinuation_of_finiteDrain`, test `formal_lean` | Each reachable state needs a finite legal path to empty queues, free grants and no live transactions. Each response pool needs positive capacity. No model of a generated network is known to meet the drain premise, see the next row |
| There is no fair continuation through the state after a non-tail request word is accepted with a declared count of one remaining word | The model of `examples/axi4_exchange.yaml` | `Wormhole.no_serviceContinuation_of_short_request`, test `dependency_certificate_lean` | Its tables pass the rank and rule checks and its `completion.applies` is true |
| A dependency file whose ranks rise along every edge has no wait cycle, and its model table passes the rule check | `nocloom_<name>.dependency.json` | `tools/gen_instance.py` and `lake env lean`, tests `dependency_certificate_lean` and `formal_lean_examples` | Every example and the 15 liveness shapes. A file without a model table gets rank and endpoint-view checks |
| A dependency file sets `completion.applies` to false for four conditions of generated logic that break `Fair`. A declared wait of an [external component](../../docs/external-components.md) that removes an endpoint assumption also sets it to false. With a model table, the Lean file then states `completion_withdrawn` and not `completes` | The `completion` field of the dependency file | The `[dependency]` and `[external-components]` cases of tests `unit_*`, test `dependency_certificate_import` | The generator decides the field from the network plan and the declarations. Lean does not check it |
| Each `cross` slot can cross in the hardware. A `bound` source has one direction and no ID. The response release equals its release cone. On the cone test networks, each ready-cone wait has a hardware graph path. Each graph edge has a netlist witness | The netlist that the generator prints as Verilog | Tests `dependency_release_cone`, `dependency_hardware_cone`, `dependency_hardware_cone_matrix` and the `[dependency]` cases of tests `unit_*` | `dependency_release_cone` skips staged routes and `scale_*` examples. The cone tests read the examples, accepted separate-path examples, the liveness shapes and `tests/data/dependency_cone`. They also read the 10 matrix networks and `scale_*` examples up to 64 by 64 endpoints. They leave out four named dependences, listed in `tests/unit/dependency_graph.cpp`. `M4` has its witness on two shapes with grants held across reads |
| While a request is open, some handshake occurs within 10 cycles | Generated Verilog of 15 network shapes with AXI4 initiators | Tests `liveness_formal_*` with SymbiYosys | A bounded check to depth 24 by default. `L2s_read_write`, `L7s_single_answer` and `L10_joined_write` have separate read and write paths, and `L10_joined_write` has the one target that is not AXI4, an AXI4-Lite target. A case name gives another depth, and L4 and L8_merged_contexts stop before most traffic ends. At depth 24, L3_one_burst stops before some runs can finish. On L1 and L2, F1 to F4 are each needed, keep the states they must allow, and lose them in a stronger form. Data is not checked |
| A known hang is detected | The `holding` release policy of `GenericNoC/Instances/TwoTargets.lean`, which keeps a grant across segments, the same fault in generated Verilog, and its graph form | `GenericNoC/Instances/TwoTargets.lean`, `GenericNoC/Instances/MultiHop.lean`, tests `liveness_formal_hang_*`, `liveness_formal_exclusions` and `hang_controls` | One fault on six shapes, where it stalls, and its graph form is a cycle. On `L7_single_answer` and `L7s_single_answer` one target answers a source at a time: the fault keeps progress and the graph has no cycle. Only `X3_one_way` and `X7_broken` stall without that fault, and `X2_one_way` keeps progress. `X1`, `X4`, `X5` and `X6` reuse held-grant hang cases, see [dependency checks](../../docs/dependency-checks.md#exclusions-and-premises). This does not describe every hang |
| Each declared wait is an edge of the checked table. No chain of waits leads from the waiting channel of a declared wait back to the channel that it waits for | The waits in `external_components` of a dependency file | `declared_in_table`, `declared_ranked` and `declared_no_return` of the generated file, by `Wormhole.Import.no_return`, tests `dependency_certificate_lean` and `formal_lean_examples` | Lean takes the declaration as given |
| No edge crosses between the endpoint-level view and the hardware wait graph, so table ranks certify the endpoint-level view. Non-external endpoint-level view edges match the lowered netlist ready cones in both directions | Endpoint-level view of a dependency file and the lowered netlist | `endpoint_view_closed` (with `EdgeTable.Kernel.viewChunkOk_sound`, `EdgeTable.Kernel.viewAllClosed_sound` and `Wormhole.Import.checkViewClosed_sound`) and `endpoint_view_acyclic` by `Wormhole.Import.endpointView_acyclic`, tests `formal_lean`, `dependency_certificate_lean`, `formal_lean_examples` and `dependency_view_cone` | Lean checks run on every example and the 15 liveness shapes. `dependency_view_cone` checks every example, 6 model shapes and 5 additional shapes including links with pipes, width adapters and crossings |
| A [response buffer](../../docs/external-component-buffers.md) sized to `min_bytes` and `min_write_responses` with admission reservation fits every arriving response. A data-returning atomic AW reserves R and B room together. A modeled bridge keeping these duties makes bounded progress on a shared response link | `GenericNoC/ComponentBuffer.lean` and a generated bridge network | `ComponentBuffer.response_always_fits`, `ComponentBuffer.run_response_never_waits`, `ComponentBuffer.can_admit_max_read`, `ComponentBuffer.can_admit_write`, `ComponentBuffer.can_admit_atomic`, `ComponentBuffer.atomic_checking_write_only_overflows` and three `tests/fail` premise checks, test `formal_lean`, plus tests `component_wait_formal` and `component_wait_bench` | Lean proves the buffer model, not external RTL. In the model, early release frees a reservation before response arrival. `component_wait_formal` runs bounded model checking to depth 30 with SymbiYosys and expects a counterexample without reservation |
| Each net and output port of the printed top module carries the netlist value of the module inputs, registers and cell outputs | Generated Verilog and its netlist, see [netlist](../../docs/netlist.md) | `NetlistCheck.check_sound`, test `netlist_roundtrip` | Every example and liveness shape. Registers, clock gates and synchronizer cells are compared one by one. Cell files are not read |
| A checked edge takes zero or more transport steps and preserves the matching invariant | The [AXI4 read refinement map](../../docs/read-refinement.md) and its model | `NetlistCheck.ReadRefinement.edge_sound`, test `read_refinement` | Single-beat reads on a direct path. Lean evaluates the check on one idle edge. SymbiYosys proves the check on every edge of two designs under endpoint assumptions |
| A checked transaction edge preserves the transport invariant and its transferred payload | The [AXI4 transaction observations](../../docs/read-refinement.md) and their model | `NetlistCheck.TransactionRefinement.edge_sound`, test `transaction_refinement` | One single-beat read or write at a time on a direct path. Lean evaluates the check on one idle edge. SymbiYosys proves the check on every edge of two designs under endpoint assumptions |
| A direct AXI4 pair refines the transport model. Its ports forward in-window requests and return responses in order, hold payloads during stalls and meet acceptance and response bounds | The generated Verilog and netlist of the [direct AXI4 fixtures](../../docs/netlist.md#port-theorems) | `rtlRefines`, `rtlSpec`, tests `rtl_proof_32` and `rtl_proof_64`. Test `rtl_proof_ar_fault` replays a wrong AR address in Lean | 32-bit data with asynchronous reset and 64-bit data with synchronous reset, each with one ungated clock. Both theorems assume reset on the first edge only and single-beat requests after reset. `rtlSpec` also assumes aligned, full-width INCR requests, ordered target responses and endpoint waits of up to two edges |
| At `s0`, the j-th final R transfer answers the j-th AR transfer from an earlier edge and returns its ID | The generated Verilog and netlist of the [read-order fixtures](../../docs/netlist.md#port-theorems) | `checkedRead`, tests `port_read_proof_1x1` and `port_read_proof_2x1` | One or two initiators and one target, `max_outstanding: 1` in `transport`, single-beat requests and target response rules. Read-order safety only |
| Equations of netlist cut components that agree on their inputs compose to the netlist equations. A formula with an unsatisfiable fragment obligation holds on every edge of each netlist that the fragment fits | The [netlist component cut](../../docs/netlist.md#component-cuts) and fragments | `NetlistCheck.Split.compose_edge`, `NetlistCheck.Symbolic.fragment_sound`, test `netlist_split` | One shared sampled edge. The test cuts every example by lowering step and checks one formula on one fragment |
| Every wait of a mesh helper route goes to a link of higher rank. So the routes of one graph with one order close no wait cycle | `MeshRank.path`, a copy of the two loops of `mesh_path` in `src/core/mesh_topology.cpp`, on every grid size | `MeshRank.wait_rises` and `MeshRank.no_wait_cycle`, test `formal_lean`. Test `mesh_rank_lean` matches `MeshRank.path` to every helper route of all four order pairs on 3 by 3, 8 by 16 and 16 by 8 grids. Test `mesh_topology_ranks` checks ranks and end cells for every helper route of all four order pairs on 645 grids of 1 to 128 cells | Route waits only. Waits through endpoints and the hardware are outside |
| The transfers that the link load report counts for a packet are the transfers of the word packing rule. They carry the bytes of the packet on every word. A flush never lowers the count. A word that is a multiple of another word never needs more transfers. The demand of a cut is at most its routed transfers. The demand of the links is the demand of the flows on their routes | The count rule of [link loads](../../docs/link-loads.md), for every word, offset and size | `LoadReport.fill_eq_transfers`, `LoadReport.adapter_conserves`, `LoadReport.transfers_split`, `LoadReport.transfers_le_words`, `LoadReport.cut_le_routed` and `LoadReport.attribution`, test `formal_lean`. In test `link_load_adapter_counts`, SymbiYosys shows that each width adapter of the examples sends the runs of the packing rule. Tests `link_load_counts_*` count the transfers of generated networks in simulation | The adapter proofs take one packet of up to four words, with the runs before the adapter as the rule gives them. The simulation cases tie the whole count to their networks only |
| Per-key `ahead` ranks preserve strict same-ID FIFO order. Each key has at most one live row with `ahead = 0`. When the buffered rows are the oldest, at most one live unbuffered row matches `native_offset`. For `K <= 2^w`, `BitVec w` ranks do not overflow or underflow. The compact shared row table conserves ownership through dual admission, native tail capture, in-order retirement and delayed release. Non-interleaving reads retain global FIFO order | Abstract slot and compact row-table model in `GenericNoC/TargetOrder.lean`, instantiated at `K = 2, 12, 16, 32, 64, 128` | `TargetOrder.same_id_fifo`, `TargetOrder.native_offset_unique`, `TargetOrder.bv_same_id_fifo`, `TargetOrder.bv_same_id_fifo_2` through `_128`, `TargetOrder.pool_ownership_conservation`, `TargetOrder.dualAdmit_preserves_inv`, `TargetOrder.markNativeDone_preserves_inv`, `TargetOrder.retireOrder_preserves_inv`, `TargetOrder.freeDelayed_preserves_inv` and `TargetOrder.non_interleave_global_fifo`, test `formal_lean` | The theorem covers abstract ordering and row lifecycle. Refinement from the generated row-table RTL remains open. See [RTL proof scope](../../docs/formal-sva.md#target-capacity-and-wrap-reads) for the 32-, 64- and 128-row shared pools |
| In the Lean model, a checked chain of word-typed byte-conserving and stall-preserving stages conserves bytes within its capacity and preserves stall stability. Separately, SymbiYosys checks wide adapters, pipes, switch outputs and crossings on generated Verilog | `GenericNoC/QueueComposition.lean`, `network.link_stages`, path reports and standalone generated Verilog modules | `QueueComposition.WordByteEdge`, `QueueComposition.checkLinkChain_conserves`, `QueueComposition.checkLinkChain_validWords` and `QueueComposition.stallChain_sound`, tests `formal_lean` and `wide_link_chains_lean`. Tests `wide_adapter_formal` and `wide_crossing_formal` run SymbiYosys with tracked bytes and dual tracked bits | Model-level composition in Lean. No checked link carries SymbiYosys results into Lean. Depth 10 crossing ORDER, OUTPUT_QUALIFIED and STALL_STABLE are bounded to 18 ticks. Test `formal_claims_records` checks the record digest and compares module and model hashes with the current tree. Proof reuse also compares the current harness hash, front-end version and run options with the record. Rerun proofs after changing the solver or other tools behind the front end |
| Striped region member index and compact local offset form a bijection between global offsets and `(member, offset)` | `GenericNoC/Stripe.lean` | `Stripe.inverse_left`, `Stripe.inverse_right`, `Stripe.member_bitvec`, `Stripe.offset_bitvec`, tests `formal_lean` and `stripe_formal_lean` | Pure arithmetic and bitvector lemmas over power-of-two member counts and stripe sizes |
| Generated stripe admission (`route_match`, `address_plane`), switch decode (`route_target`), outlet local translation (`awaddr`, `araddr`) and cut-point equalities match the YAML definition | Generated Verilog and netlist of striped designs | `tools/prove_stripe_rtl.py`, `NetlistCheck.check_sound`, `bv_decide`, test `stripe_formal_lean` | Uses `bv_decide` (LRAT checked, trusts the Lean compiler like `native_decide`). Does not cover initiator tracker (`stripe_destinations`) or packetizer group (`stripe_groups`) decoders |
| Packetizer stripe cuts, burst address order, cross-member serialization and response merge hold on one striped AXI4 probe | Generated packetizer RTL (4 members, 16-byte stripes, capacity 1) | `tests/stripe_formal.py` (`abc pdr` prove, `smtbmc z3` cover), test `stripe_formal_sby` | Single outstanding context with up to 4 cut packets. Engine-neutral SVA assertions for multi-context networks live in `tests/stripe_properties.sv`, which CTest does not run |

## What has no proof

| Statement | Status | Work needed for a proof |
| --- | --- | --- |
| The transport model and port trace supply the progress premises for direct AXI4 completion | `Wormhole.ReadRefinement.checked_port_completes` and `Wormhole.ReadRefinement.port_completes_of_progress` hold given five progress premises. Four are transport progress, and `Wormhole.ReadRefinement.answer_alone_does_not_complete` shows that the trace and model alone do not supply them | A refinement that derives the progress premises by relating target port transfers to model steps |
| The full generated network refines the model | No proof of `CircuitRefinementInv` for a network | A proof covering all transport paths and hardware features of the network |
| Every generated Verilog network is free of deadlock | The checked AXI4 exchange model has a reachable state with no finite drain | A service continuation proof for the intended model states and refinement of the full network |
| A network with unmet clauses in its `completion` field completes its transactions | No completion theorem is stated. The statement does not hold for every run | None. See [output files](../../docs/outputs.md#dependency-graph) for the settings that remove each unmet clause |
| The four conditions of the `completion` field are all the ways generated logic breaks `Fair` | Each clause has a reason in the table below, not a proof | A proof of each clause for the arbiters, targets and clocks of generated Verilog |
| An external component keeps its declared waits and has no other wait | The declaration is an input. Nothing compares it with the component | A model of the component and a proof that it refines the declaration |
| A network without a model table completes its transactions | Lean checks its ranks and takes wait coverage as a premise | A model that states more than 4096 endpoint pairs, several outputs for one destination, and bound sources with several paths |
| Slot capacities and context counts equal the storage of generated Verilog | A rule derives them from the network plan. They are not compared with the Verilog | A comparison with the storage of generated Verilog |
| Every generated network completes its accepted requests under endpoint assumptions | `rtlSpec` proves bounded response on the two direct fixtures under its premises. Test `transaction_completion` proves its cycle assertions on two direct designs with SymbiYosys under endpoint assumptions. Bounded checks only for the exclusion shapes with solver checks. SymbiYosys `prove` does not converge on the eight exclusion shapes | Unbounded proofs for the other shapes, including the exclusions |
| Data correctness and timing bounds for all generated networks | `rtlSpec` checks the stated payloads and bounds on the direct fixtures. Transaction simulation checks data on the configurations in the [test suites](../../tests/SUITES.md) | A port proof for the other configurations and traffic patterns |

## Build and check

```sh
lake build
python3 tools/run_checks.py
```

`run_checks.py` rejects missing `lean` or `lake` and another Lean version. It
writes beneath `.lake/build/checks`, or `--work DIR`, without clearing it first.
CTest registers `formal_lean` and `netlist_roundtrip` in tier `release`.
`dependency_certificate_import` (`quick`, `ci`) checks edge import without Lean.
`dependency_certificate_lean` (`formal`, `release`) checks certificates and rank
rejection, and fails without Lean or with another version.

## Model and assumptions

`Wormhole.lean` defines a transition system. Each slot presents one head word.
An output belongs to one input until a `tail` word passes. A word without `tail`
retains the grant. The holder's next word must keep the same destination.
Downstream storage is a bounded slot, a bounded target-context pool or a sink.

| Declaration | Meaning | Evidence and limitation |
| --- | --- | --- |
| `cross` | Words can change destination while the slot holds a grant | `check_declarations.py` compares interleaving targets and their consumers with the generated map. It cannot detect a wrong plan and map |
| `contig` | Injection keeps the destination of the open stream | Declaration checks exclude conflicting target behavior. They do not check request streams |
| `ahead` | A segment continues only when its next word is present for the same destination | Declaration checks and two response-release shapes provide limited RTL evidence |
| `bound` | A source waits for its answers before requesting another target | Declaration checks inspect ID width and direction. They do not inspect the source's request-hold logic |

`Step.fire` continues a segment only with a following word for the same
destination. `Step.cut` ends the segment otherwise. An endpoint lacking
`contig` and `ahead` requires `mayHold`, `cross` and the matching graph edges.

## Fair and generated Verilog

`Fair` has six clauses. `room` is the model test for space behind an output.
Each clause, and each place where `room` finds space without a check, needs a
source in generated Verilog or in the endpoints. `tests/run_liveness_formal.py`
assumes F1 to F4 about the endpoints and checks the rest on the Verilog.

| Label | Endpoint assumption of the liveness test |
| --- | --- |
| F1 | Sources raise RREADY and BREADY within 1 cycle, 4 cycles on L4 |
| F2 | W comes within 1 cycle of its AW |
| F3 | Targets raise ARREADY, AWREADY and WREADY within 1 cycle while they have room |
| F4 | A target with open reads offers a word within 1 cycle, and passes over an open read that can go at most two times |

| Clause or `room` case | Given by | In the liveness test |
| --- | --- | --- |
| `arb_fair` | An output arbiter with a wait bound. Test `arbiter_library_formal` proves the bound for `round_robin`, `fifo` and `rotating_priority` with 2 to 5 candidates, `fifo` also with 8 | Checked on Verilog with `round_robin` |
| `fire_fair` | Valid and ready handshakes while every clock runs | Checked on Verilog |
| `seg_finite` | Packets of bounded length | Checked on Verilog |
| `cont` | Write data from sources and response words from targets | Assumed: F2, F4 |
| `pool_fair` | Targets that answer, so that their contexts free | Assumed: F4 |
| `answer` | Targets that answer | Assumed: F4 |
| `room` at a target context | Targets that take a request while they have room | Assumed: F3 |
| `room` at a source | Sources that take responses | Assumed: F1 |

The `completion` field of the dependency file names the clauses that a network
does not meet. See [output files](../../docs/outputs.md#dependency-graph). The
graph and model tables come from one plan. Rule coverage checks their
consistency, without comparing their behavior against RTL. `wfCheck` requires
response coverage in `answers`.

## Graph rules

Each blocking condition must have its required graph connection. The rule lemmas
establish required pairs, and `checkCoverage` checks their connections.

| Rule | Blocking resource | Waiting resource | Lemma |
| --- | --- | --- | --- |
| `arbitration` | Another input's grant | Head word | `block_arbitration` |
| `nextWord` | Downstream head | Head word | `block_nextWord` |
| `nextGrant` | Downstream head | Held grant | `block_nextGrant` |
| `poolWord` | Response head | Head word | `block_poolWord` |
| `poolGrant` | Response head | Held grant | `block_poolGrant` |
| `holdAcross` | Head at or upstream of a holder that can change destination | Held grant | `block_holdAcross` |
| `context` | Slot head | Transaction in or owed by the slot | `head_routed`, `head_in_range` |

Context points rank above graph nodes, block no resource and need no edge. A
live transaction holds a `ctx` point while a word occupies a slot, or a `wait`
point otherwise. Each transaction event reduces its variant: remaining
uninjected words times `hopMax`, plus remaining transport steps. Under `Fair`,
held points eventually advance and the transaction completes.

`tools/edge_use.py` classifies graph edges as `used`, `helper`, `environment`,
`summary` or `outside`. Unused edges still constrain rank. An unrequired edge
between hold points is `unexplained` and fails the check.

## Theorem scope

| Theorem | Statement |
| --- | --- |
| `noClosedResourceWait` | W2 excludes a closed blocked set on a legal run |
| `no_stall` | W2 and W3 exclude a held point stalling forever on a compliant run |
| `advances_on_every_compliant_run` | A held point advances with its owner under W2 and W3 |
| `deadlock_free` | W2, W3, W6 and W7 give pending work a compliant advancing run |
| `Wormhole.checked_deadlock_free_of_finiteDrain` | Checked tables, positive response pool capacities and a finite drain from each reachable state give pending work a fair advancing run. No model of a generated network is known to meet the drain premise |
| `Wormhole.structural` | A checked instance satisfies W2 |
| `Wormhole.instanceLemmas` | `Fair` supplies W3 |
| `Wormhole.liveWork_held` | Live work holds a point |
| `Wormhole.checked_transaction_completes` | Every live transaction ends on a legal `Fair` run |
| `Wormhole.checked_transaction_delivered` | An accepted token ends with no words in slots. Words leave only through sinks |
| `Wormhole.answers_run` | Response words belong to live transactions whose requests arrived and return to their requesters |
| `Wormhole.no_restart` | An ended token cannot be accepted again |

A token denotes one transaction, not a reusable bus ID. `Step.inject` declares
its word count and requires the last word to end it. Response injection requires
the whole request to arrive first. Context accounting excludes ended
transactions by definition, so it cannot expose a context leak. A target that
never answers violates `Fair`.

`CircuitRefinementInv` maps each circuit step to one or more model steps in an
invariant. `CircuitRefinement` uses one model step per circuit step. `map_legal`
and `stall_map` carry a legal circuit run and a circuit stall to the model.
`Toy` satisfies `ServiceContinuation`.

| Hardware detail | Model limitation |
| --- | --- |
| Per-target K and separate read/write pools | One context count per response slot. Full AXI targets (AXI4, AXI3, AXI5 and ACE5-Lite) have K. Other targets free a context when the bus completes, so they have K plus the slot capacity. AXI4-Lite direction changes are not modeled |
| FIFO occupancy and pipeline stages | One capacity per slot: the link pipe slots in front of its head and a target's response pipe, at least 1. Width adapters and crossings do not count |
| W channel | Request words follow `Step.inject` rules without an RTL comparison |
| Split packets | Pieces of one burst have no shared relation |
| Source pools | Uninjected words hold no resource. Source grant retention while waiting for a pool is unchecked |
| Gather, merge, ID tables, gating, wake-up, resets, width conversion and locked transfers | No corresponding model behavior |

## Trust and instances

The kernel library permits `propext`, `Classical.choice` and `Quot.sound`.

| Theorem | Up to 3000 distinct edge pairs | Larger, default | Larger, `--kernel` |
| --- | --- | --- | --- |
| `certificate`, `acyclic`, `no_closed_wait`, `endpoint_view_acyclic` | Kernel rank chunks | `native_decide` rank check | Kernel rank chunks |
| `endpoint_view_closed` | Kernel view chunks | `native_decide` view check | Kernel view chunks |
| `declared_in_table`, `declared_ranked` | Kernel | `native_decide` | `native_decide` |
| `declared_no_return` | Kernel | Inherits `declared_ranked` | Inherits `declared_ranked` |
| `index_ok` | Absent. The index comes from kernel chunks | `native_decide` | `native_decide` |
| `wf_ok`, `hops_ok`, `heads_ok`, `covered_ok` | Kernel | `native_decide` | `native_decide` |
| `structural_ok`, `completes`, `delivered` | Kernel | Inherit the compiled checks | Inherit the compiled model checks |
| `caps_ok`, `completion_withdrawn` | Kernel | Kernel | Kernel |

`native_decide` adds trust in `Lean.ofReduceBool` and `Lean.trustCompiler`.
The axiom check uses the distinct edge count and `--kernel` option.

`tools/gen_instance.py` supplies the hardware tables. Without a model table,
`no_closed_wait` takes rule coverage as a premise.
See [Combining the local checks](../../docs/dependency-checks.md#combining-the-local-checks).

Use the CLI output `nocloom_<name>.dependency.json` as `GRAPH.json`.

```sh
python3 tools/gen_instance.py GRAPH.json Network OUT.lean
lake env lean OUT.lean
```

| Import field | Supported value |
| --- | --- |
| `format` | `nocloom.dependency` |
| `format_version` | JSON integer `2`. The importer rejects booleans and floats |
| `orientation` | `blocker_to_blocked` |
| `result.status` | `no_cycle` |
| `completion` | `applies`, `theorems` `["completes", "delivered"]` and `unmet` rows of `clause`, `subject` and `reason` |
| `nodes` | Nodes with a nonnegative integer `rank`, checked by Lean |
| `edges` | Four columns: `[source, destination, rule, group]` |
| Edge `group` | Nonnegative integer. Only `0`, an ordinary edge, is supported |
| Top-level `groups` | Absent or empty |
| `external_components` | Absent, or components whose waits each have an `edge` that is an `external_wait` edge of `edges` |

Edges point from blocker to blocked node by index. The importer checks the rule
group and removes duplicates. An edge with a nonzero group fails with
`NCL_CERTIFICATE_ALTERNATIVE_GROUP`. An edge with a wrong column count or a
group that is not a nonnegative integer fails with
`NCL_CERTIFICATE_EDGE_FORMAT`. A nonempty top-level `groups` or a status other
than `no_cycle` also fails conversion. A declared wait without its
`external_wait` edge fails with `NCL_CERTIFICATE_DECLARATION`.

A missing, malformed or contradictory `completion` field fails with
`NCL_CERTIFICATE_SCOPE`. With a model table, `caps` and `pool_caps` need a
positive value per slot and response slot. Each failure in this section exits
`3` before touching proof output (also with `--graph-only` and `--kernel`). Exit
`0` means output was written. Exit `2` reports argument parsing errors.

Conversion does not check a certificate. Lean must accept the generated proof.
Ranks that do not rise along an edge fail a certificate theorem (`chunk` in the
kernel, `certificate` with `native_decide`), also when the file says `no_cycle`.

`GenericNoC/Instances/TwoTargets.lean` compares the release policies `perWord`,
`contiguous` and `holding`. The first two satisfy the rules. `holding` fails
W2 for every graph. `GenericNoC/Instances/MultiHop.lean` shows a multi-hop hang.
`GenericNoC/Instances/Requests.lean` holds a two-word request and answer.
`tests/fail` and marked `tests/data` files fail as `run_checks.py` expects.

Alternative groups have no model representation. A timeout rule needs timer
expiry in `env` and a rule lemma. During the timer, the slow blocker adds a
bounded `ready` delay. Only the certificate-selected branch adds a `need`.
