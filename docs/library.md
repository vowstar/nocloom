# Library

The C++20 core accepts typed definitions and returns artifacts in memory,
without file I/O or printed diagnostics.

## Build requirements

| Tool | Required version | Known to build with |
| --- | --- | --- |
| CMake | 3.24 or newer | 3.24, 3.28, 3.31 and 4.3 |
| Ninja | No version check | |
| C++ compiler | C++20 | GCC 13 to 16, Clang 18 to 23 |
| nlohmann_json | 3.11.3 or newer | 3.11.3 and 3.12.0 |
| yaml-cpp | 0.8.0 or newer | 0.8.0 and 0.9.0 |
| CLI11 | 2.4.1 or newer | 2.4.1, 2.6.2 and 2.7.2 |

The packages of Ubuntu 24.04, Debian 13 and Fedora 43 meet these requirements.

```sh
# Ubuntu 24.04 and Debian 13
sudo apt install g++ cmake ninja-build nlohmann-json3-dev libyaml-cpp-dev libcli11-dev
# Fedora 43
sudo dnf install gcc-c++ cmake ninja-build json-devel yaml-cpp-devel cli11-devel
```

A build with `NOCLOOM_BUILD_TESTS` also needs these tools.

| Tool | Required version |
| --- | --- |
| CMake | 3.28 or newer, for the memory reservations of tests |
| Catch2 | 3.4.0 or newer within version 3 |
| C compiler | C11, for generated header checks |
| Python 3, Make, Yosys, Verilator | No version check |
| Icarus Verilog | CI uses 13.0. CMake checks only that the tool is present |
| clang-format, cppcheck | No version check. The project uses clang-format 23.1 and cppcheck 2.21. Older versions can report differences |
| A second C++20 compiler | Clang when the main compiler is GCC, GCC when it is Clang. No version check. `NOCLOOM_DETERMINISM_COMPILERS=OFF` removes this requirement |

Tests with the `formal` label also need SymbiYosys (`sby`) with the Z3 solver,
slang, and Lean 4.24.0 with `lake`. They also need CaDiCaL 2.1, which the Lean
release includes. The direct AXI4 port proofs and fault replay require ABC
(`yosys-abc` or `abc` on `PATH`). The read-order tests require rIC3 1.5.2.

CMake finds CaDiCaL and rIC3 and prints their versions. It does not check the
other formal tools. The tests fail without the tools they need. The `quick`
label needs none of them.

Test `atomic_alu_lean` uses CaDiCaL 2. It takes `NOCLOOM_SAT_SOLVER` when
set, or looks beside `lean` and then on `PATH`. It fails without a solver.

Test `atomic_read_progress_formal` needs the CaDiCaL header `cadical.hpp` and
its library. Set `NOCLOOM_CADICAL_INCLUDE` and `NOCLOOM_CADICAL_LIBRARY` if
CMake does not find them. The Lean release does not include them.

## Build and install

```sh
cmake -S . -B build -G Ninja -DNOCLOOM_BUILD_TESTS=OFF -DNOCLOOM_BUILD_EXAMPLES=OFF
cmake --build build
cmake --install build --prefix "$PWD/build/install"
```

The build creates static libraries only. `BUILD_SHARED_LIBS` has no effect. Set
`CMAKE_PREFIX_PATH` to the absolute installation prefix when configuring a
consumer.

| Package component | Imported target | Purpose |
| --- | --- | --- |
| `Core` | `nocloom::core` | Typed definitions, validation and generation |
| `Config` | `nocloom::config` | Strict YAML parsing |
| `IO` | `nocloom::io` | File reads and artifact writes |
| Default package | `nocloom::nocloom` | Available components through one interface |

A consumer that uses all installed components needs these lines in its
`CMakeLists.txt`. The imported targets set the C++20 requirement.

```cmake
cmake_minimum_required(VERSION 3.24)
project(consumer LANGUAGES CXX)
find_package(nocloom CONFIG REQUIRED)
add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE nocloom::nocloom)
```

A core-only consumer uses
`find_package(nocloom CONFIG REQUIRED COMPONENTS Core)` without a YAML parser.
Link its target to `nocloom::core`. The
[C++ example](../examples/generate_from_definition.cpp) constructs and generates
a complete definition.

## Build configuration

| CMake variable | Default | Purpose |
| --- | --- | --- |
| `NOCLOOM_BUILD_CONFIG` | `ON` | YAML and file adapters |
| `NOCLOOM_BUILD_CLI` | `ON` for a top-level build | CLI executable |
| `NOCLOOM_BUILD_EXAMPLES` | `ON` for a top-level build | API example programs |
| `NOCLOOM_BUILD_TESTS` | `ON` for a top-level build | Test targets. Also requires `BUILD_TESTING=ON` |
| `NOCLOOM_TEST_DEPS_REQUIRED` | `ON` | Configuration fails when a test tool is missing |
| `NOCLOOM_DETERMINISM_COMPILERS` | `ON` | Registers the test that needs a second C++20 compiler |
| `NOCLOOM_OTHER_CXX` | Empty | Path of that second compiler. Empty searches `PATH`. A path that fails the configure check stops configuration |
| `NOCLOOM_IPXACT_SCHEMA_DIR` | Empty | IEEE 1685-2009 schema directory. Registers the IP-XACT schema test, which also needs `xmllint` |
| `NOCLOOM_CADICAL` | `cadical` on `PATH` | CaDiCaL 2.1 for the Lean SAT checks. Test `formal_tools` checks the version |
| `NOCLOOM_RIC3` | `rIC3` on `PATH` | rIC3 1.5.2 for the read-order tests. Test `formal_tools` checks the version when set or found |

A top-level build defaults to the `Release` build type. A build with tests
requires clang-format and cppcheck. CMake checks the stated dependency versions.
The CLI requires the configuration adapter. A core-only integration can disable
both. A parent CMake project can use `add_subdirectory` and link
`nocloom::core`.

## API calls

| Call | Input and result |
| --- | --- |
| `config::parse` | YAML text and optional source label. Returns `ParsedDefinition` |
| `validate` | Definition, generation options and an optional source location map. Checks the composed hardware, map and requested outputs. Returns status |
| `make_plan` | Definition, an optional source location map and optional validation options. Returns an immutable normalized `Plan` |
| `emit` | Plan and generation options. Returns artifacts |
| `generate` | Definition and generation options. Validates, plans and emits artifacts |
| `add_address_table` | Artifact set with one map and bundle. Adds address table files |
| `plan_link_stages` | Plan and an optional source location map. Returns the definition with the [planned stage lists](path-report.md#plan). With generation options it plans from their [timing results](timing-results.md) |
| `timing_results` | Plan, timing reports, design fingerprint and generation options. Returns the [timing results](timing-results.md#timing-reports) of the reports |
| `link_loads` | Plan, traffic matrix and an optional source location map. Returns the [link load report](link-loads.md). `config::parse_traffic` and `io::load_traffic` read a matrix. `link_loads_json` and `link_loads_csv` print the report |
| `config::parse_timing_results`, `config::parse_timing_report` | Text of a results file or a timing report. Return typed results or a typed report |
| `add_ipxact` | Definition, artifact set and IP-XACT options. Adds a component XML file |
| `version` | Returns the generator version |
| `io::load_definition` | Path to a `.yaml` or `.yml` file. Returns `ParsedDefinition` |
| `io::load_timing_results`, `io::load_timing_report` | Path to a results file or a timing report. Return what the parsers return |
| `io::write_artifacts` | Artifact set and a new output directory. A parsed definition as third argument locates [`NCL_IO_CASE`](cli.md#letter-case-in-file-names) in it. Returns `io::WriteReport`. Its `written_paths` member lists the written artifact paths, relative to the output directory |

`ArtifactSet` contains `Artifact` values with relative `path` and `text` fields.
Failed results contain diagnostics without a value.

Each output flag in `GenerationOptions` defaults to `false`.
`validate` runs the same checks as `generate` for the flags you set.
`generate` and `emit` add the requested artifacts in memory and list them in
the bundle.

| Flag | Artifacts |
| --- | --- |
| `cdc_constraints` | [CDC timing constraints and preserve list](timing-constraints.md#cdc-constraints) |
| `c_header` | [C headers](outputs.md#c-headers) for address windows and error log registers |
| `address_table` | [Address tables](outputs.md#address-table) in JSON and CSV |
| `ipxact` | [IP-XACT component](outputs.md#ip-xact) with the default component identifier |
| `netlist` | [Netlist](netlist.md) that the top module prints |
| `verify_manifest` | Netlist and its [verify manifest](netlist.md#verify-manifest) |
| `path_report` | [Path report](path-report.md) |
| `refinement` | [AXI4 read refinement map and netlist](read-refinement.md) |

C headers need no address table output. A macro name conflict produces
`NCL_C_HEADER_NAME`. Use `add_ipxact` with `IpxactOptions` to set the component
identifier.

`ValidationOptions` has the members `cycle_limit` and `contributor_limit`.
They limit both the [route cycle report](network.md#route-cycle-report) and
[rejected component wait cycles](external-components.md#rejected-cycles).
`validate` and `generate` read them from `GenerationOptions::validation`.
`make_plan` takes them as its third argument.

Configuration errors and expected file errors return diagnostics. Allocation
failures and other exceptional runtime failures can throw exceptions. The core
does not terminate the process on a configuration error. Source locations affect
diagnostics only.

`ParsedDefinition::definition` contains the network definition.
`ParsedDefinition::options` contains the generation configuration.
`ParsedDefinition::sources` maps field paths to source locations for
diagnostics. Pass the parsed `definition` and `options` to `generate`. See
[artifact path rules](#artifact-writes) and
[output directory rules](cli.md#validation-and-generation).

## Tree topology helper

`tree_topology` creates directional exchange graphs from a tree description.
Each `TreeNode` has a name, optional parent, target list and optional clock
domain. See [generate_tree.cpp](../examples/generate_tree.cpp) and
[topology.hpp](../include/nocloom/topology.hpp).

## Tree requirements

The helper accepts 1 to 128 nodes and requires initiator names attached to the
unique root. Targets can attach to any node. Parent-to-child request edges have
reversed response edges. It preserves node names and optional domains, and
equivalent input permutations produce identical graphs.

Empty branches are rejected. The helper performs no I/O and selects no
connectivity, arbitration or transport configuration. Validate the complete
definition to check endpoint identities, domains and resource limits.

## Mesh topology helper

`mesh_topology` creates explicit request and response graphs with fixed
X-then-Y or Y-then-X routes. See the [mesh topology helper](mesh-topology.md)
for its parameters, route orders and example.

## Artifact writes

Artifact paths must be unique basenames containing only letters, digits,
underscore, hyphen or dot. The file writer rejects empty, dot and parent paths,
and empty artifact sets. If writing fails partway, diagnostics list created
files. The writer does not roll them back.

## Dependency licenses

See [attribution](attribution.md) for licenses and installed materials.
