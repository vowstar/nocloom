# NocLoom

![NocLoom. Weave your interconnect.](docs/image/logo.svg)

[![Build](https://github.com/vowstar/nocloom/actions/workflows/build.yml/badge.svg)](https://github.com/vowstar/nocloom/actions/workflows/build.yml)

An open-source on-chip interconnect generator.

NocLoom is a command-line tool (CLI) and a C++20 library. Define AXI5,
ACE5-Lite, AXI4, AXI3, AXI4-Lite, APB, AHB, Wishbone and TileLink networks in
YAML or C++. NocLoom generates synthesizable Verilog-2001 with switches,
protocol adapters, width converters and clock domain crossings (CDC).

NocLoom 0.13.2 is the latest release.

![A mixed-protocol SoC network with two clock domains.][soc]

See [soc_mixed.yaml](examples/soc_mixed.yaml) for this network.

![A 4x4 mesh network from a declared graph and explicit routes.][mesh]

See [mesh_axi.yaml](examples/mesh_axi.yaml) for a 3x3 mesh of this kind.

[soc]: docs/image/topology-soc.svg
[mesh]: docs/image/topology-mesh.svg

## Quick start

Run from the repository root. The build needs CMake, Ninja, a C++20 compiler,
nlohmann_json, yaml-cpp and CLI11. Ubuntu 24.04, Debian 13 and Fedora 43 have
suitable packages. See [build requirements](docs/library.md#build-requirements)
for versions and install commands.

```sh
cmake -S . -B build -G Ninja -DNOCLOOM_BUILD_TESTS=OFF -DNOCLOOM_BUILD_EXAMPLES=OFF
cmake --build build
```

To install the library and the CLI, run
`cmake --install build --prefix "$PWD/build/install"`, or name another prefix.
See [Build and install](docs/library.md#build-and-install). Write this
definition to `build/soc_fabric.yaml`. An initiator connects to an external bus
manager, and a target connects to an external bus subordinate.

```yaml
schema_version: 10
name: soc_fabric
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: cpu, clock_domain: main, protocol: axi4, data_width: 64, len_width: 8}
  - {name: dbg, clock_domain: main, protocol: axi4_lite, data_width: 32}
targets:
  - {name: mem, clock_domain: main, protocol: axi4, data_width: 32, len_width: 8,
     attributes: amba, mappings: [{base: '0x0', size: '0x10000'}]}
  - {name: uart, clock_domain: main, protocol: apb4, data_width: 32, attributes: amba,
     mappings: [{base: '0x10000', size: '0x1000'}]}
connectivity:
  cpu: [mem, uart]
  dbg: [uart]
output: {backend: verilog, language: verilog_2001}
```

The network narrows 64-bit `cpu` traffic to 32-bit `mem` and bridges AXI4 and
AXI4-Lite requests to APB `uart`.

| Field | Meaning |
| --- | --- |
| `schema_version` | The schema version must be 10 |
| `reset_ports` | `reset_n` is the active-low reset input of the network |
| `test_ports` | `test` is an input that opens the clock gates during testing. Domains have clock gates by default |
| `id_width` | The example does not set it. The AXI ID ports then have the default width of 4 bits |
| `len_width` | The width of the AxLEN ports. The default is 4 bits. A standard AXI4 port has 8 bits |
| `attributes` | `axi5`, `ace5_lite`, `axi4`, `axi3`, `axi4_lite`, `apb5`, `apb4`, `ahb_lite` and `ahb5` targets must set it. With `amba`, the CACHE, PROT or HPROT outputs of the target follow the Arm® AMBA® attributes of the request. AHB5 requires `amba`, as do targets with AxDOMAIN and AxCACHE, `cmo_on_read`, or write maintenance and line-hint opcodes with AWCACHE. Other targets can use `zero` for constant outputs |

Validate the definition. Then generate the output files into a new directory.

```sh
build/nocloom validate build/soc_fabric.yaml
build/nocloom generate build/soc_fabric.yaml --out-dir build/generated
```

`validate` prints `Definition is valid` and `generate` prints `Generated 6
files`. If the output directory exists, `generate` stops with `NCL_IO_EXISTS`
and exit code 3. Use a new directory. See
[CLI](docs/cli.md#validation-and-generation).

Top module `nocloom_soc_fabric` is in `build/generated/nocloom_soc_fabric.v`.
Simulation also needs `nocloom_clock_gate.v` and `nocloom_synchronizer.v` from
that directory. Initiator ports have names such as `nl_i_cpu_awaddr`, and target
ports have names such as `nl_t_mem_awaddr`.

More definitions are in [examples](examples), including `apb_domains.yaml` (two
domains), `axi4_graph.yaml` (declared topology), `axi5_atomic.yaml` (`target`
and `network` atomic modes), `wishbone_registered_feedback.yaml` (Wishbone
burst tags) and `tilelink_uh_target.yaml` (TL-UH packet contexts).

## Integration

| Topic | Notes |
| --- | --- |
| Bundle sources | `nocloom_<name>.bundle.json` lists `simulation_sources` and `synthesis_sources`. See [Output files](docs/outputs.md) |
| Technology cells | Without `cells` bindings, both lists include simulation-only behavioral models for clock gates and synchronizers. For synthesis, bind library cells as [Technology cells](docs/technology-cells.md) describes. Simulation with bound cells also needs `library_cell_models` or your library models |
| FPGA clock gating | Top-level `clock_gating: false` disables automatic gates and keeps synchronizers. Set it for an FPGA because the behavioral clock gate contains a latch |
| Internal signals | The flat top module can instantiate clock gates, synchronizers and, with [link parity](docs/link-parity.md#synthesis), parity keep buffers. Its internal signals use `nl_internal_v<N>`. `value/<N>` in the map is the signal `nl_internal_v<N>`, except for a stage inside a synchronizer. `network.storage` lists each resource's signals, such as `source/cpu/pipe/aw`. See [Map fields](docs/map-fields.md) |
| Verilator | With default settings, Verilator reports `CMPCONST` and `UNSIGNED` warnings for most networks and exits nonzero. Pass `-Wno-CMPCONST -Wno-UNSIGNED` |
| CDC constraints | Use `generate --cdc-constraints` and apply the [CDC constraints](docs/timing-constraints.md#cdc-constraints) |
| Progress | External managers and subordinates must meet the [progress requirements](docs/timeout-and-progress.md#shared-request-and-response-paths). Managers must deliver every W beat of a started write and accept R beats in finite time. A violation can stop the network until reset |
| Reset | Reset all domains together. When resetting one domain alone, ensure no traffic crosses its boundary |

## Features

| Area | Supported |
| --- | --- |
| Initiator protocols | `axi5`, `ace5_lite`, `axi4`, `axi3`, `axi4_lite`, `apb5`, `apb4`, `apb3`, `ahb_lite` (AHB-Lite), `ahb5`, `wishbone`, `tl_ul` and `tl_uh` |
| Target protocols | `axi5`, `ace5_lite`, `axi4`, `axi3`, `axi4_lite`, `apb5`, `apb4`, `apb3`, `apb2`, `ahb_lite` (AHB-Lite), `ahb5`, `wishbone`, `tl_ul` and `tl_uh` |
| [Wishbone cycles](docs/wishbone.md) | 32-bit or 64-bit classic and pipelined reads and writes, byte SEL, ERR, optional target RTY as error, explicit byte or word addresses. Classic targets can send registered feedback bursts with CTI and BTE. Classic initiators accept these ports and ignore their values |
| [TileLink](docs/tilelink.md) | 32-bit or 64-bit ports. TL-UL supports single-beat Get and Put with multiple sources in flight. TL-UH supports multibeat Get and Put up to 4096 bytes and completes Intent locally. TL-UH initiators with `atomic: true` and targets with `atomic: target` support ArithmeticData and LogicalData up to 8 bytes. Targets share 1 to 16 packet contexts across reads and writes. TL-UL defaults to one context |
| AXI5, AHB5 and APB5 properties | [AXI5](docs/axi5.md) extends AXI4 and supports [untranslated transactions](docs/axi5-untranslated.md), [memory tagging](docs/axi5-mte.md) and [atomic transactions](docs/axi5-atomic.md). [ACE5-Lite](docs/ace5-lite.md) adds shareable transactions, read cache maintenance and [extended opcodes](docs/ace5-lite-opcodes.md). AHB5 uses [4 HPROT bits by default or 7, and optional HNONSEC and HMASTER](docs/ahb.md#ahb5-basic-properties). See [AHB5 exclusive transfers and user signals](docs/ahb5.md) for HEXCL, HEXOKAY and user field limits. [APB5](docs/user-signals.md#apb5-user-ports) carries PAUSER, PBUSER and per-byte PWUSER and PRUSER groups of 1 to 4 bits. See [target monitor IDs](docs/exclusive-access.md#target-monitor-ids) and [exclusive cache attributes](docs/exclusive-access.md#cache-attributes) |
| Endpoint count | 1 to 256 initiators, 1 to 256 targets |
| Topology | One generated request switch and one generated response switch, or declared request and response graphs of 1 to 128 switches each. Reads and writes share the graphs, or take [separate paths](docs/read-write-paths.md) |
| Endpoint data width | AXI5, ACE5-Lite, AXI4, AXI3, AHB-Lite and AHB5: 32, 64, 128, 256, 512 or 1024 bits. AXI4-Lite, Wishbone and TileLink: 32 or 64 bits. APB: 8, 16 or 32 bits |
| Network data width | 32 or 64 bits (`transport.data_width`). The default is the narrowest endpoint data width, where APB counts as 32 bits and the maximum is 64 bits. Both network widths accept the endpoint widths above |
| Link words and packet limits | A link word has 4, 8, 16, 32, 64 or 128 bytes. The default network word is at most 32 bytes. A link with no explicit width can inherit a 64-byte or 128-byte word from its end switches. Each [pipe stage](docs/pipes.md#stage-lists) follows its side of the chain of width adapters. A connected pair with a full AXI initiator can cap its packets at a power of two of at least one [alignment word](docs/packets.md#bounded-packets) |
| Address width | 2 to 48 bits. [Full AXI](docs/protocols.md), AHB and Wishbone initiators need at least 12 bits. [TileLink initiators](docs/tilelink.md) need enough bits to address their largest transfer. APB initiators use at most 32 bits. APB, AHB, Wishbone, TileLink and AXI4-Lite targets use at most 32 bits |
| [Address stripes](docs/address-stripes.md) | AXI4, AXI3 or AXI4-Lite initiators reach 2 to 256 (a power of two) AXI4, AXI3 or AXI4-Lite target flows in equal power-of-two stripes. Each member gets a compact local interval, with stripe-boundary packet cuts, optional cache-line checks and C header macros |
| Clock domains | 1 to 64. More than one domain needs a `topology` whose switches name their clock domains. Clock domain crossings connect asynchronous clocks, or related clocks divided from one root |
| Endpoint clock gating | One gate per zone, one shared gate, a transport gate only, a protocol gate only, or no endpoint gate. See [clock gates](docs/clocks-and-resets.md#clock-gates) |
| AXI5 interface checks | [Odd parity](docs/axi5-interface-checks.md) on data or on all supported AXI5 and ACE5-Lite port signal groups |
| Link parity | Optional odd [parity](docs/link-parity.md) on the header and payload of each transfer on a link. An error output for each clock domain that holds an endpoint or a switch, and optional error log records |
| Timing results | The [path report](docs/path-report.md) and the stage plan can take [timing results](docs/timing-results.md) of static timing analysis in place of delay estimates |
| Link loads | A [link load report](docs/link-loads.md) for a traffic matrix of AXI INCR bursts. It gives transfers, capacity and load at every link position and at declared cuts. It states limits, not throughput |
| Transactions | Several AXI transactions in flight, AXI5 atomic transactions, exclusive access, target timeouts and decode-miss errors. AXI4 and AXI3 targets accept up to 128 packets in flight, with optional split read and write pools. See [target capacity](docs/target-capacity.md) |
| Scheduling levels | Fixed levels from 0 to 7 on [full AXI](docs/protocols.md), AHB-Lite and AHB5 initiators to full AXI targets, or on 32-bit APB networks. Full AXI initiators support AxQOS maps. AXI5, ACE5-Lite and AXI4 targets can drive AxQOS from the level |
| Bandwidth limits | A full AXI or 32-bit APB initiator can have a byte budget. A shaper holds requests while the initiator is over the budget. A marker selects the level from the budget instead. See [Scheduling](docs/scheduling.md) |
| Endpoints with levels | In a network with scheduling levels, a full AXI target must be at least as wide as the network. Full AXI initiators and targets can be read-only or write-only |
| Routing | NocLoom fixes each route at generation. It rejects [route cycles](docs/network.md#route-cycle-report), [cycles through declared waits](docs/external-components.md#rejected-cycles) and [covered hardware wait cycles](docs/dependency-checks.md) before writing output |
| Output files | Always: Verilog-2001 RTL and three JSON files, which are the map, the bundle and the dependency graph. Optional: IP-XACT (`--ipxact`), address table (`--address-table`), CDC constraints (`--cdc-constraints`), C headers (`--c-header`), netlist (`--netlist`), verify manifest (`--verify-manifest`), path report (`--path-report`) and read refinement map (`--refinement`) |
| C++ library | In-memory generation, tree and mesh topology helpers, and a CMake package. Mesh routes go X then Y or Y then X, one order per graph. The core library does no file I/O and prints nothing |

## Limits

| Not supported | Detail |
| --- | --- |
| Wishbone options | No LOCK or user tags. Burst tags require classic cycles. Pipelined targets reject `max_outstanding` above 16. See [Wishbone](docs/wishbone.md) |
| Other protocols | For example ACE, ACE5-LiteDVM, AXI5-Lite and APB2 initiators. ACE5-Lite DVM messages and the rejected properties of the [AXI5 property table](docs/axi5-properties.md) |
| AXI5 data side widths | Poison, trace and data user ports on AXI5 and ACE5-Lite ports wider than 128 bits. Data user ports on ACE5-Lite. Memory tagging on ports narrower than 64 bits or wider than 256 bits. See [AXI5 data side](docs/axi5.md#data-side) |
| TileLink | TL-UL and TL-UH targets support one flow. Coherent channels are unsupported. Without `atomic: true`, TL-UH initiators deny atomic messages and do not conform to TL-UH. Atomic messages above 8 bytes are always denied. See [TileLink](docs/tilelink.md#errors-and-progress) for progress rules |
| AHB5 parity check signals | Unsupported |
| AHB arbitration and responses | No multi-manager arbitration or HSPLIT. RETRY and SPLIT on two-bit `ahb_lite` targets fail the packet |
| Other RTL languages | The output is Verilog-2001 only |
| Adaptive routing | A route does not change with the load |
| Partial reach of sub-page windows | Within one 4 KiB page, each route class of an initiator that reaches any sub-page routing window must reach all such windows of the initiator. That class need not reach windows of the initiator's default target. This rule applies to full AXI initiators with `max_outstanding` above 1. See [Address map](docs/address-map.md#target-mappings) |
| Scheduling | Nonzero levels exclude AHB targets, other mixed protocol networks, exclusive access and target timeouts. AHB sources have no AxQOS map, shaper or marker |
| Separate read and write paths | Scheduling levels, AxQOS maps, shapers and markers. TileLink and Wishbone endpoints and error logs. An initiator issue pipe and target arrival, dispatch and response pipes. Atomic transactions reaching an atomic target. These produce `NCL_READ_WRITE_PATHS`. See [read and write paths](docs/read-write-paths.md#unsupported-options) |
| Wide transport words | Direct attachments to a 64-byte or 128-byte node accept only AXI4 and AXI3. AXI5 and ACE5-Lite routes cannot cross a 64-byte or 128-byte node or link. Scheduling levels are rejected in any network with a 64-byte or 128-byte word (`NCL_TRANSPORT_WORD_COMBINATION`). See [wide transport words](docs/width-conversion.md#wide-transport-words) |
| APB5 optional signals | PWAKEUP, parity check signals and RME PNSE are unsupported |
| AXI3 locked accesses and write data interleaving | The ingress rejects AxLOCK `10` without target access. If the other fields are valid, the start address selects DECERR on a miss and SLVERR on a hit. With `slverr_only`, both get SLVERR. W follows AW order at each port. See [AXI3](docs/protocols.md#axi3) |
| Preservation of non-modifiable narrow bursts | The default `narrow_bursts: merge` can pack narrow beats regardless of AxCACHE. See [width transformation details](docs/width-conversion.md#width-transformation-details) |

The CLI rejects an invalid definition before it writes files. It reports a
field path, a message, the file line and column when known, and a [diagnostic code](docs/diagnostics.md).

## Documentation

| Manual | Content |
| --- | --- |
| [Definition](docs/definition.md) | Top-level fields, YAML shorthand, C++ types and value limits |
| [Clocks and resets](docs/clocks-and-resets.md) | Domains, resets, gates, cells, [crossings](docs/clock-crossings.md) and CDC constraints |
| [Network](docs/network.md) | Connectivity, graphs, routes, route classes, target flows, arbitration, pipes, [read and write paths](docs/read-write-paths.md) and [link parity](docs/link-parity.md). [External components](docs/external-components.md) declare waits outside the network |
| [Address map](docs/address-map.md) | Mappings, [address stripes](docs/address-stripes.md), address inputs, decode misses and error responses |
| [Protocols](docs/protocols.md) | Initiator and target protocols, width conversion and packets |
| [AXI5](docs/axi5.md) | Properties, [ACE5-Lite](docs/ace5-lite.md), [extended opcodes](docs/ace5-lite-opcodes.md), [untranslated transactions](docs/axi5-untranslated.md), [memory tagging](docs/axi5-mte.md), [atomic transactions](docs/axi5-atomic.md), [data side](docs/axi5-data.md) and [interface checks](docs/axi5-interface-checks.md) |
| [TileLink](docs/tilelink.md) | Shared fields and integration, [TL-UL](docs/tilelink-ul.md), [TL-UH initiators](docs/tilelink-uh-initiators.md) and [TL-UH targets](docs/tilelink-uh-targets.md) |
| [Wishbone](docs/wishbone.md) | Shared fields and signals, [classic cycles](docs/wishbone-classic.md), [pipelined cycles](docs/wishbone-pipelined.md) and [registered feedback bursts](docs/wishbone-registered-feedback.md) |
| [Transactions](docs/transactions.md) | Initiator bursts in flight, target IDs, read interleaving, [AXI5 atomic transactions](docs/axi5-atomic.md), exclusive access and timeouts |
| [Target capacity](docs/target-capacity.md) | Target `max_outstanding` limits by protocol (AXI4 and AXI3 up to 128), split pools, local read rules and storage |
| [Scheduling](docs/scheduling.md) | Levels, AxQOS maps, bandwidth shapers and bandwidth markers |
| [Output files](docs/outputs.md) | Map, bundle, dependency graph, [IP-XACT](docs/ipxact.md), address table, CDC constraints, C headers and [path report](docs/path-report.md) |
| [Dependency checks](docs/dependency-checks.md) | Four wait checks, hardware wait coverage matrix, exclusions and acyclicity limits |
| [Timing results](docs/timing-results.md) | Slacks and delays of static timing analysis for the path report and the stage plan |
| [Link loads](docs/link-loads.md) | Traffic matrices, transfer counts, capacity, cuts, occupancy and cache stages |
| [C headers](docs/c-headers.md) | Address and error log register macros |
| [Error logging](docs/error-logging.md) | Register windows, [capture](docs/error-log-capture.md), filters and alarms |
| [Library](docs/library.md) | Build requirements, CMake packages, C++ API, tree and mesh topology helpers |
| [CLI](docs/cli.md) | Validation, generation, semantic diff and exit codes |
| [Diagnostics](docs/diagnostics.md) | Diagnostic codes and the conditions that produce them |

## Development

Tests also need Catch2, Python 3, Make, Icarus Verilog, Yosys, Verilator,
clang-format, cppcheck and a second C++20 compiler. CI uses Icarus Verilog 13.0,
and Lean 4.24.0 with its CaDiCaL 2.1 for the `ci` formal tests.
A test builds the CLI with the second compiler and compares outputs. Set
`-DNOCLOOM_DETERMINISM_COMPILERS=OFF` to omit the test and its compiler requirement.

```sh
cmake -S . -B build -G Ninja -DNOCLOOM_BUILD_TESTS=ON -DNOCLOOM_BUILD_EXAMPLES=ON
cmake --build build
ctest --test-dir build -L '^edit$' --output-on-failure
cmake --build build --target clang-format
cmake --build build --target cppcheck
```

The `edit` label selects quick checks and short simulations. The `ci` label
selects the tests that the Build workflow runs. `ctest --test-dir build` runs
all tests.

Formal tests also need SymbiYosys (`sby`) with Z3, slang, Lean
4.24.0 with `lake`, and CaDiCaL 2.1, which the Lean release includes.
The direct AXI4 port proofs and fault replay require ABC (`yosys-abc` or `abc`
on `PATH`). The read-order tests require rIC3 1.5.2.
The `clang-format` target reformats the sources in place.

[tests/SUITES.md](tests/SUITES.md) describes the test tiers and resource limits.
The suite runner plans 8 GiB of memory per test slot and keeps 16 GiB or more
free. [tests/VERIFICATION_POLICY.md](tests/VERIFICATION_POLICY.md) describes
which tests a change needs. [formal/lean/README.md](formal/lean/README.md) lists
what the Lean proofs and SymbiYosys checks of generated Verilog show, with tests
and limits. [AXI4 transport refinement](docs/read-refinement.md) lists the
checks of one direct AXI4 initiator and target pair.

Commit messages follow
[Conventional Commits](https://www.conventionalcommits.org/). Add a
`Signed-off-by` line to each commit with `git commit -s`. This line states that
you agree to the
[Developer Certificate of Origin](https://developercertificate.org/).

Contributions are licensed under the Apache License 2.0. A contribution to the
content that NocLoom supplies in the output files is also licensed under the
NocLoom Output Permission 1.0.

## License

The generator is under the [Apache License 2.0](LICENSE). The content that
NocLoom supplies in the output files is under the
[NocLoom Output Permission 1.0](LICENSES/LicenseRef-NocLoom-Output-1.0.txt).
That permission lets you use, modify and distribute the content under terms of
your choice, without attribution or notices.

Dependency licenses and trademark notices are in
[Attribution](docs/attribution.md).

The permission also covers NocLoom-supplied content in files from the
[`formal/sva` verification generator](docs/formal-sva.md).
