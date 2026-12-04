# Netlist

`--netlist` adds `nocloom_<name>.netlist.txt` with one hardware
[record](#format) per line. The bundle lists it with role `netlist`.
This flag adds only the netlist.

## Lean check

The Lean checker in `formal/lean/NetlistCheck` reads the top module and the
netlist file. It reads the module as the Verilog-2001 subset that NocLoom
prints, and rejects any other text.

| Part of the module | The check |
| --- | --- |
| Text | Printing the parsed module gives back the text, byte for byte |
| Ports and declarations | Equal to the ports and values of the netlist |
| Combinational drivers | Each continuous assignment or parity keep buffer drives its value or output. The theorem `check_sound` proves that each declared net and output port carries the netlist value for the same inputs, register and clock gate outputs. A compiled Lean program applies the check to each design, so this result also trusts the Lean compiler |
| Registers, clock gates, synchronizer cells | Compared one by one with the netlist |
| Parity keep buffers | One instance per `keep` value, with the exact width, instance name and pin connections |

For a `keep` value, the printer uses decimal numbers for value `i`,
operand `a` and width `w`.

```text
_nocloom_parity_keep #(.WIDTH(w)) nl_internal_vi_keep (.d(nl_internal_va), .q(nl_internal_vi));
```

Both pins connect to whole nets of width `w`. The cell model assigns `d` to `q`.

The check covers the top module and netlist. Cell files are outside its
scope. CTest runs `netlist_roundtrip` on every example and on definitions
with link parity enabled. See the [read refinement map](read-refinement.md)
for the transport step checker.

## Checks of the Verilog meaning

`check_sound` uses Lean's semantics for the printed subset. These tests
compare sampled values and structure with other tools.

| Test | What it compares |
| --- | --- |
| `rtl_differential` | Each design of `netlist_roundtrip` runs in the simulator of `NOCLOOM_SIM`, and its netlist runs in Lean with `netlist_trace`, on one random stimulus. Every port and register is compared at every step, and every net at sampled steps |
| `rtl_differential_mutants` | 17 changes of the Lean meaning. Each change must give a different value on some design. One change, signed order in the netlist and the Verilog reading, passes `check_sound` |
| `rtl_second_parser` | slang elaborates each design as IEEE 1364-2005. Its ports, nets, drivers, registers and cells must equal the netlist |

The theorems `Trace.evalAll_eq` and `Trace.next_eq` prove that `netlist_trace`
computes `Netlist.eval` and `Split.update`. The comparison covers the values
that the stimulus reaches. Inputs change only while every clock is low. There
is no `x` or `z`, and the cell models are the ones that NocLoom writes.

The three tests are in tier `release`. Tier `ci` runs `rtl_differential_small`
on four designs and the signed order change. See the
[design list](../tests/run_netlist_roundtrip.py) and
[clock variants](../tests/run_rtl_differential.py).

## Port theorems

CTest runs `rtl_proof_32` with 32-bit data and asynchronous reset, and
`rtl_proof_64` with 64-bit data and synchronous reset, on direct AXI4 pairs.
The proofs use `check` to compare Verilog with the netlist and bind ports by name.
Both proofs and fault replay require ABC (`yosys-abc` or `abc` on `PATH`).

`rtlRefines` maps every `Admitted` run to a transport run from empty state.
`rtlSpec` uses the following premises.

| Premise | Requirement |
| --- | --- |
| `Admitted` | Reset is active on the first edge and released on later edges. The initiator offers only single-beat reads and writes after reset |
| `AxiSources` | The initiator offers aligned, full-width INCR requests |
| `AxiTargets` | The target offers R and B in request order, with the matching IDs and without EXOKAY. R follows its AR and has RLAST set. B follows its AW and W |
| `AxiWaits` | Endpoint waits last at most two consecutive edges. This covers stalls on target AR, AW and W and initiator R and B. It also covers waiting for the target to offer R or B for an open request. When one of AW or W has transferred at the initiator, the same bound applies to waiting for the other offer |

`rtlSpec` proves ordered AR and AW forwarding within the 64 KiB window.
Forwarded AR and AW keep the address, length, size, burst, protection and
ID. They carry the mapped cache field and a cleared lock. In-window writes
also forward W in order, with matching strobes, enabled bytes and WLAST.

R and B match their initiator requests in order and carry the matching IDs.
R has RLAST set, and B follows its W. In-window responses carry the target
status and OKAY read data. Out-of-window requests receive DECERR. Read data
is zero on errors.

Target AR, AW and W and initiator R and B hold VALID and the checked payload
while stalled. Initiator AR, AW and W stall for at most 17 consecutive edges.
Each accepted AR or AW gets its response within 81 edges. An in-window
request also gets its target AR or AW handshake within 81 edges.

See the [fault list](../tests/rtl_mutants.py) and the
[fault test](../tests/run_rtl_mutants.py) for changes that preserve the theorem.

CTest runs `port_read_proof_1x1` and `port_read_proof_2x1` on fixtures with one
or two initiators, one target and `max_outstanding: 1` in `transport`.
Reset is active on the first edge and released on every later edge. After
reset, each initiator offers only single-beat reads and writes. The target
transfers R only while a read is open. On each target R transfer, RLAST is
high exactly on beat ARLEN + 1 of the oldest open read. The target asserts
BVALID only for an open write.

`checkedRead` proves that the j-th final R transfer at `s0` answers its j-th
AR transfer. The AR transfer occurs on an earlier edge, and R carries its
ARID. The count of AR transfers minus final R transfers at `s0` stays between
zero and three. The theorem proves read-order safety only. It gives no
progress guarantee or response deadline.

CMake takes CaDiCaL and rIC3 from `NOCLOOM_CADICAL` and `NOCLOOM_RIC3`, or
finds `cadical` and `rIC3` on the path, and prints their versions. Test
`formal_tools` fails unless Lean is the version in `formal/lean/lean-toolchain`
and CaDiCaL is 2.1. Lean 4.24 rejects the LRAT proofs of CaDiCaL 3.0. The Lean
release includes CaDiCaL 2.1. `formal_tools` runs in tier `ci`.

The read-order tests use rIC3 1.5.2 to produce a certificate. The
`formal_tools` version check runs when CMake finds or is given rIC3.

The trusted base of `rtlRefines`, `rtlSpec` and `checkedRead` includes
`propext`, `Classical.choice`, `Quot.sound`, `Lean.ofReduceBool` and
`Lean.trustCompiler`. This includes Lean's compiled evaluation of the
structural and certificate checks.

ABC and rIC3 supply candidate invariants. Lean checks that reset establishes
each invariant, each step preserves it and it implies the checked property.
CaDiCaL supplies LRAT certificates, which Lean checks. All three solvers are
outside the trusted base.

The theorems use Lean's Verilog-2001 subset. All registers share one ungated
clock. The model samples two-valued signals and reset on rising edges.

## Verify manifest

`--verify-manifest` writes the netlist and `nocloom_<name>.verify_manifest.json`.
The bundle lists them as `netlist` and `verify_manifest`. The manifest starts
with `_license` and refers to netlist values by number.

| Field | Content |
| --- | --- |
| `format_version` | 1 |
| `module` | Top module name |
| `netlist`, `map` | The netlist file and the map file. The map lists the storage resources |
| `reset` | `asynchronous` or `synchronous`, as in the netlist |
| `ports` | Each port: `name`, `input` (true for an input), `width` and `value`, the input value or the value that drives the output |
| `parts` | Per lowering step: `step`, `kind`, `registers`, the `clocks` and `resets` of those registers, `inputs` (values of other parts that it reads) and `outputs` (its values that other parts or output ports read) |
| `origins` | For each value, the number of its part |
| `channels` | Each channel at a pipe, switch output, link, crossing or width adapter boundary: `name`, `valid`, `ready`, `clock`, `reset` and `fields`. Each field gives `name`, `width` and `value`. Unused fields have `null` values. Transport fields use names such as `last`, and later fields use positions such as `field21`. AXI endpoint pipe fields start at `field0`. Source packet and marker pipes can also use positions |
| `signals` | Named internal values, such as arbiter owners, pipe slot flags and pool boundaries. Pool boundary names can also appear as channel values |

The `clock` and `reset` of a channel are those of the domain that samples its
handshake. The clock is the clock port of the domain. For a divided or enabled
domain it is the domain clock gate, before power gating of regions.

A step is named by the place the generator lowered it, such as
`switch/req/n1>node/n0:arbiter`. A step inside another step adds its name after
a colon. The kind is the first word of the innermost name, for example
`arbiter`, `multiplexer`, `input`, `pipe`, `crossing`, `switch`, `source`,
`target`, `component` or `clock_gates`. Values outside every step have kind
`glue`. Glue holds no register. A driven wire and its zero constant belong to
the step of the value that finally drives the wire.

## Component cuts

`formal/lean/tools/split_netlist.py` takes a netlist, its verify manifest and a
path for the component cut. Each part becomes one component. The cut lists each
value's reads from other components, including the clock and reset of a
register.

From the repository root, generate a netlist and its cut. The commands use
the installed CLI and the Lean toolchain for this repository.

```sh
mkdir -p build
nocloom generate examples/apb_simple.yaml --verify-manifest --out-dir build/component-cut
out="$PWD/build/component-cut"
python3 formal/lean/tools/split_netlist.py "$out/nocloom_peripheral_bus.netlist.txt" \
    "$out/nocloom_peripheral_bus.verify_manifest.json" "$out/peripheral_bus.cut"
cd formal/lean
lake build netlist_split
.lake/build/bin/netlist_split \
    "$out/nocloom_peripheral_bus.netlist.txt" "$out/peripheral_bus.cut"
```

The checker verifies the owners, imports and combinational order. Lean
proves that local equations with matching imports give the full netlist
equations on a common rising edge. The cut describes the circuit equations.
Transport model steps and clock crossing behavior require their own checks.

A fragment (`NetlistCheck/Fragment.lean`) lists the equations of some parts
and the widths of the values they read. `#unsat_obligation`
(`NetlistCheck/Obligation.lean`) gives a formula over a fragment to CaDiCaL 2.1.
Lean checks the LRAT output with its own checker, which has a Lean proof and
runs as compiled code through `Lean.ofReduceBool`. The SAT problem of a part
holds only its fragment.

`Fragment.fits` compares the fragment with the netlist, and `fragment_sound`
then gives the formula on every common rising edge of the netlist. A formula
that reads a register after the edge describes the circuit only when the
netlist has one clock and no clock gate. The checks of `Fragment.fits` and
`Netlist.wf` use `native_decide`. These results trust the Lean compiler as well
as the kernel.

`netlist_split` compares each manifest field with the netlist, cuts every
example and checks the cut. On `axi4_graph` it runs `netlist_check` on the
Verilog and the netlist. It then uses the arbiter and multiplexer fragment of
one switch output to prove that at most one input is ready. That formula reads
no register after the edge. Two changes must fail: a stale fragment against a
changed netlist, and a ready that ignores the selection.

In tier `ci`, the test compares the `netlist_roundtrip` manifests, including
divided, enabled and gated clocks and separate paths that join.

`GenericNoC.QueueComposition.Chain.sound` joins queue contracts that agree on
their shared transfers. The joined queue keeps delivery order and holds at most
the sum of the component capacities.

## Format

Lines that start with `#` are license comments. The other lines are records,
in the order below. Ports, values and registers are numbered from 0 in line
order. Register k is the k-th value with operation `state`.

| Record | Meaning |
| --- | --- |
| `netlist 1` | Format version |
| `module <name>` | Top module name |
| `reset asynchronous` or `reset synchronous` | When registers clear |
| `port input <width> <name>` or `port output <width> <name>` | One port, in module order |
| `value <width> <operation> <fields>` | One value. It comes after the values it reads |
| `state <value> <next> <clock> [<reset> <reset value>]` | One register: output value, next value, clock and optional low-active reset |
| `driver <port> <value>` | The value of an output port |
| `synchronizer <value>` | A register that is a synchronizer stage |
| `end` | End of the records |

| Operation | Fields | Value |
| --- | --- | --- |
| `input` | port | The input port |
| `constant` | literal | The literal |
| `zero_extend` | a | a with zero high bits |
| `unsigned_less` | a b | 1 when a is less than b |
| `equal` | a b | 1 when a equals b |
| `bit_not`, `bit_and`, `bit_or`, `bit_xor` | a, or a b | The bitwise operation |
| `keep` | a | The unchanged value of a through a parity buffer |
| `subtract` | a b | a minus b, modulo 2 to the power of the width |
| `select` | c a b | a when c is 1, else b |
| `slice` | a offset | `width` bits of a from bit L up, where L is the literal of constant value offset |
| `concat` | a b | a in the high bits, b in the low bits |
| `state` | register | The register output |
| `clock_gate` | clock enable test | The clock, gated by enable or test |

## Bound SystemVerilog properties

Use the [bound property generator](formal-sva.md) to check ready/valid
boundaries and endpoint capacities with the verify manifest.
