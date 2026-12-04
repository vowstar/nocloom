# Bound SystemVerilog properties

The property generator reads a verify manifest, netlist and map. Keep the map,
bundle and RTL with the manifest. Use Python 3.9 or newer with `fcntl.flock`.
The output filesystem must support exclusive locks on directories. Run this
example from the repository root.

```sh
nocloom generate tests/formal/sva/lite.yaml --verify-manifest --out-dir build/sva-dut
python3 formal/sva/generate.py build/sva-dut/nocloom_sva_lite.verify_manifest.json \
    build/sva-dut/nocloom_sva_lite.netlist.txt build/sva-check \
    --select 'pipe/pipeline/rsp/*'
```

| Output | Contents |
| --- | --- |
| `properties.sv` | Checker modules with SystemVerilog assumptions, assertions and covers |
| `bind.sv` | Named port connections in the generated top module |
| `plan.json` | Top module, checkers, proof input digests, depths and required property labels |

The NocLoom-supplied content in all three files is covered by
[NocLoom Output Permission 1.0](../LICENSES/LicenseRef-NocLoom-Output-1.0.txt).
The SystemVerilog headers and the plan's `_license` object identify the permission.

Writers lock each output directory during checks and replacements.
Each path must be unused or name a regular file. Input aliases fail the check.
Each replacement is atomic. Different directories can publish concurrently.
After interruption, regenerate and check both output digests in `plan.json`.

## Run a checker

Without `--select`, the tool binds all available checkers. Find their names
in `checks[].case` in `plan.json`. Select one checker per engine run by name
or glob pattern. Elaborate it with the generated Verilog, any cell models,
and the checker and bind files. `unsupported` lists known boundaries that
need other checks.

Use the bundle's `simulation_sources` for the generated Verilog. Pass
`--rtl-source` once per additional RTL file or cell model the engine uses.
Each RTL file must have a distinct basename.

Set the clocks and active-low resets from `clocks` and `resets_n`. These
lists name top-level ports. Built-in checkers still sample at the bound
clock and use the local reset, including its synchronization delay.
Built-in checker registers follow the DUT's register reset mode.

Let the named `cutpoints` take free values in their clock domains. The input
hold assumptions are in the checker. Constrain each port in `assume_high`
to 1 to open the region gates on the checker's clock path. This also bypasses
any divider that shares the port. For multi-clock runs, configure the clock
relationships required by the checker.

| Checker | Assertions and required witnesses |
| --- | --- |
| Pipe | Occupancy, visibility and ordered payload. Witness a stalled offer when full, a drain from full to empty, and an output stall. A static bypass has a separate case |
| Switch output | Output hold, exclusive transfer, matching transfers and payload, and service of the grant owner. Check grant retention during stalls and transfers until a packet or response segment ends. Witness an output stall and service of each input. Multi-input switches also witness contention and a held grant. Switches that accept non-tail beats witness repeated service of the same grant owner |
| Switch with a configured unconditional release bound | Count other completed packet or response segment grants while a request waits continuously. Witness service after waiting. The bound is in releases |
| Width adapter | Output hold and an input hold assumption. Witness transfers on both faces and output stall. Witness a deserializer gathering ordered groups from one wide word |
| AXI4 and AXI4-Lite endpoint pool | Check capacity, admission and retirement. Witness full occupancy and drain at the local boundary. AXI4 targets use the single-entry or slot-table counter layout |

Fixed-priority and level-filtered arbiters have no unconditional release
bound. Clock crossings, source arbiters without named boundaries and
external components need separate checkers. The width adapter contract
covers ready/valid behavior.

The plan lists unsupported logging and endpoint pool contracts, including
atomic transactions. Selecting one of those checkers fails with its reason.
The same networks still have checks for switches, pipes and width adapters.
AXI4 row-table pools need a checker that binds their row and order queues.

When a write pipe shares registers with a packetizer, the pipe checker
covers its handshakes and independent fields. The shared data and write
strobes require a checker that keeps the packetizer in the proof.

Link load reports describe traffic demand and cannot supply RTL properties.

For a wide round-robin switch, a rank gives the distance to a waiting
request in the service order. Each release by another input reduces that
rank. The initial rank is at most the number of other inputs.

AXI4 pool checks compare admissions with requests and count new admissions
per cycle. The source check tracks burst boundaries from handshakes. For narrow
bursts split into single-beat packets, each packet occupies a slot. This
includes each continuation packet.

The AXI4-Lite source check tracks a reservation from an offered head and
clears it when the head transfers. The offer stays valid with the same
direction during a stall. Each reservation requires a matching offer.

For each AXI4-Lite target direction with one pool, the checker matches
admissions to requests. The write check compares the open-packet state
with the state implied by accepted beats, including cycles without a
transfer. For a direction with multiple pools, it checks the capacity
and accounting of each pool.

At an AXI4 target, accepting the address or data of a write head can reserve
a slot before the head transfers. The checker tracks both the reservation
and the remaining beats. A read-only outlet keeps its first-beat reservation
clear.

On multi-slot outlets without exclusive owner ordering, a buffered first
beat gets its address slot when the slot is free. It also gets the slot
in the cycle when the previous write moves out. At the dispatch input,
the checker assumes that the write head length agrees with the packet's
last beat. Upgrade markers leave the write beat count unchanged.

For abstract retirement, each release frees a unit already in the pool.
For a registered AXI4 target release, the checker cuts at the completion
input and checks the release one cycle later.

Single-slot AXI4 outlets with direct admission keep the retirement logic
that ends the active write burst. If a response merge returns the read slot,
its tail can arrive on or after the outlet's last response beat transfers.
When that tail is distinct from the pool's release signal, the checker
requires the tail to release the slot.

AXI4-Lite targets keep their local response logic. AXI4 read queues keep
it when dispatch or response merging separates queue and pool retirement.

## Depth and results

The generator computes the depth in steps. Its inputs include the slots,
contexts, conversion ratio, arbitration and local reset delay.

```text
fill  = reset + max(1, slots, outstanding, contexts) * (beats + wait)
        + arbitration + sync + path_slots + 2
depth = fill + 2 * beats + 4
```

Report results as JSON with `format_version` set to `2` and `plan_sha256`
set to the SHA-256 of the exact plan file. Have the engine wrapper compute
`input_sha256` from the files it reads, in the same form as the plan. The
`rtl` and
`extension_sources` objects map basenames to SHA-256 digests. The
`checker` and `bind` fields hold the digests of `properties.sv` and
`bind.sv`. Set `extension_bindings` to the digest of the bindings JSON,
or null if there are no extensions. The gate requires both digest records
to match before it checks the property results.

In `properties`, give each result an `instance`, `label`, `status` and,
where applicable, `depth`. Use the instance and property label from the plan.

The gate accepts a `proven` assertion or one `bounded` through the planned
depth. Give covers the `covered` status and their witness depth. Each cover
must have a witness at least four steps before the planned depth.

Report vacuity with the Boolean `vacuous: true` or `status: vacuous`. Vacuity
fails either kind of property. Missing results, duplicates and counterexamples fail.

```sh
python3 formal/sva/gate.py build/sva-check/plan.json results.json
```

## Bind another checker

Pass a JSON file with `--extensions`. The file contains a list of bindings.
Each entry gives the checker `name` and SV `module`, nonempty `clocks` and
`resets_n` selector lists, and a `ports` map.

Give at least one label in each of `assertions` and `covers`. Use distinct
labels for all properties.
Use `ports` to bind the checker's sampling signals. Pass `--extension-source`
once per SystemVerilog file used by the extension. Use distinct basenames
and supply the same files when elaborating the design.

Each port entry gives a `width` and a `signals` list. A selector names a top
port, a manifest signal, or a channel member. Use an object with `channel`
and `member` to select `clock`, `reset`, `valid`, `ready` or a data field.
The list joins selectors from the most to the least significant bits.

Use `{"width": 8, "constant": 0}` in `signals` for a constant. To free a
whole port, use `{"width": 8, "symbolic": true}` as its port entry. The
plan includes that port's bound wire in `cutpoints`.
Use `{"and": ["valid_port", "ready_port"]}` to bind a handshake. Every
operand of `and` must select one bit.

An extension can also list `inputs` to free and set fields from the depth
formula in `depth`. Use nonnegative integers that fit a signed 32-bit
literal for `parameters`. Give wider or packed values as
`{"width": 48, "value": 4294967296}`.

The [example binding](../tests/formal/sva/lite_bindings.json) joins two
packet markers for the [fragment checker](../tests/formal/sva/extension.sv).
In the command above, pass the following options in place of the pipe
selection to generate this checker.

```sh
--extensions tests/formal/sva/lite_bindings.json \
    --extension-source tests/formal/sva/extension.sv --select response_fragment_stall
```
