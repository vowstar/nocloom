# Netlist

`--netlist` adds `nocloom_<name>.netlist.txt`. It lists the hardware that
`nocloom_<name>.v` prints, one record per line. The bundle lists the file with
role `netlist`. The flag adds nothing else to the other files.
The [format](#format) section at the end lists the records.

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

For a `keep` value, `i` is its number, `a` its operand number, and `w` its
width. The printer uses the decimal forms of these numbers in the instance.

```text
_nocloom_parity_keep #(.WIDTH(w)) nl_internal_vi_keep (.d(nl_internal_va), .q(nl_internal_vi));
```

Both pins connect to whole nets of width `w`. The cell model gives `q` the
value of `d`.

The check covers the top module and netlist. Cell files are outside its
scope. CTest runs `netlist_roundtrip` on every example and on definitions
with link parity enabled. See the [read refinement map](read-refinement.md)
for the transport step checker.

## Checks of the Verilog meaning

`check_sound` uses the Lean meaning of the printed subset. Three tests compare
that meaning with other tools. They are evidence, not proof.

| Test | What it compares |
| --- | --- |
| `rtl_differential` | Each design of `netlist_roundtrip` runs in the simulator of `NOCLOOM_SIM`, and its netlist runs in Lean with `netlist_trace`, on one random stimulus. Every port and register is compared at every step, and every net at sampled steps |
| `rtl_differential_mutants` | 17 changes of the Lean meaning. Each change must give a different value on some design. One change, signed order in the netlist and the Verilog reading, passes `check_sound` |
| `rtl_second_parser` | slang elaborates each design as IEEE 1364-2005. Its ports, nets, drivers, registers and cells must equal the netlist |

The theorems `Trace.evalAll_eq` and `Trace.next_eq` prove that `netlist_trace`
computes `Netlist.eval` and `Split.update`. The comparison covers the values
that the stimulus reaches. Inputs change only while every clock is low. There
is no `x` or `z`, and the cell models are the ones that NocLoom writes.

The three tests are in tier `release`. `rtl_differential_small` runs four small
designs and the signed order change in tier `ci`.

CMake takes CaDiCaL and rIC3 from `NOCLOOM_CADICAL` and `NOCLOOM_RIC3`, or
finds `cadical` and `rIC3` on the path, and prints their versions. Test
`formal_tools` fails unless Lean is the version in `formal/lean/lean-toolchain`
and CaDiCaL is 2.1. Lean 4.24 rejects the LRAT proofs of CaDiCaL 3.0. The Lean
release includes CaDiCaL 2.1. `formal_tools` runs in tier `ci`.

Tests `rtl_proof_32`, `rtl_proof_64` and `rtl_proof_ar_fault` need ABC
(`yosys-abc` or `abc` on `PATH`).
The direct AXI4 fault matrix in `rtl_mutants_32` and `rtl_mutants_64` also
uses ABC to search for traces and Lean to replay them.

Tests `port_read_proof_1x1` and `port_read_proof_2x1` need rIC3 1.5.2.
`formal_tools` checks the version when CMake finds rIC3 or
`NOCLOOM_RIC3` names it.

## Verify manifest

`--verify-manifest` writes the netlist and `nocloom_<name>.verify_manifest.json`.
The bundle lists them with the roles `netlist` and `verify_manifest`. The flag
adds nothing else to the other files. The manifest names netlist values by
their number. Like the other JSON files, it starts with the field `_license`.

| Field | Content |
| --- | --- |
| `format_version` | 1 |
| `module` | Top module name |
| `netlist`, `map` | The netlist file and the map file. The map lists the storage resources |
| `reset` | `asynchronous` or `synchronous`, as in the netlist |
| `ports` | Each port: `name`, `input` (true for an input), `width` and `value`, the input value or the value that drives the output |
| `parts` | Per lowering step: `step`, `kind`, `registers`, the `clocks` and `resets` of those registers, `inputs` (values of other parts that it reads) and `outputs` (its values that other parts or output ports read) |
| `origins` | For each value, the number of its part |
| `channels` | Each channel at a pipe, switch output, link, crossing or width adapter boundary: `name`, `valid`, `ready`, `clock`, `reset` and `fields`. Each field has a `name`, a `width` and a `value`. A field that the hardware does not use has the value `null`. Transport fields carry their names, such as `last`. Fields after the transport fields keep their position as name, such as `field21`. The fields of a pipe on an AXI channel at an endpoint port are `field0` and up |
| `signals` | Named internal values, such as arbiter owners, pipe slot flags and pool boundaries. Pool boundary names can also appear as channel values |

Source packet and marker pipes can also use positional field names.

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

The test also compares the manifests of the other `netlist_roundtrip` designs,
of divided, enabled and gated clock domains and of separate paths that join.
The test runs in tier `ci`.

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
