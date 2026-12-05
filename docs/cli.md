# CLI

The CLI validates YAML definitions, generates files and compares definitions or
maps. Definition inputs use the `.yaml` or `.yml` extension.

## Validation and generation

After you build the CLI, run these commands from the repository root. The output
directory must be new, its parent must exist, and its path must contain no
symbolic link.

```sh
build/nocloom validate examples/tree_apb.yaml
build/nocloom generate examples/tree_apb.yaml --out-dir build/generated
```

`validate` and `generate` run the same checks on the definition, the composed
hardware, its map and the requested outputs. They report the same diagnostics
for these checks. `validate` writes no files.

Both commands take `--target verilog` and use it by default. They also accept
`--ipxact`, `--address-table`, `--cdc-constraints`, `--c-header`, `--netlist`,
`--verify-manifest`, `--path-report` and `--refinement`.
Each flag enables the checks for that output. `generate` also writes the
requested [output files](outputs.md).

`--timing-results`, `--timing-report`, `--timing-unit` and `--timing-design`
give [timing results](timing-results.md) of the design to both commands.

`validate` and `generate` accept two limits of the
[route cycle report](network.md#route-cycle-report) and of
[rejected component wait cycles](external-components.md#rejected-cycles).

| Option | Default | Meaning |
| --- | --- | --- |
| `--cycle-limit` | 4 | Cycles reported for each route direction, and for declared component waits, 1 to 1024 |
| `--contributor-limit` | 8 | Contributors listed for each wait. A contributor is a route. 0 lists all |

A negative number, a fraction, a word or a value above 4294967295 is a command
syntax error. A cycle limit of 0, or from 1025 to 4294967295, is rejected with
`NCL_VALIDATION_OPTION` and exit code 1.

A cycle through a declared wait fails validation and generation with
`NCL_COMPONENT_WAIT_CYCLE` and notes that list the
[waits of the cycle](external-components.md#rejected-cycles). A covered
[hardware wait cycle](dependency-checks.md) fails with `NCL_DEPENDENCY_CYCLE`.
Both failures return exit code 1 before `generate` writes any output.

`loads <definition> --traffic <file> --out-dir <dir>` writes the
[link load report](link-loads.md) of a traffic matrix as JSON and CSV. It
takes `--format` and its own `--contributor-limit`. `validate --traffic <file>`
checks the matrix. Both commands print the
[peak load intervals](link-load-report-fields.md#command-output).

`--version` reports the generator version.

| Exit code | Meaning |
| --- | --- |
| 0 | Success, or equal diff inputs |
| 1 | Invalid definition or limit, unsupported generation or invalid comparison input |
| 2 | Command syntax error |
| 3 | An `NCL_IO_` code, for example a read or write failure, an unsafe output path or an output directory that is present |
| 4 | Diff found changes |

A file failure can leave partial output. Its diagnostic notes list files created
before failure. The CLI does not overwrite or roll back that directory.

## Letter case in file names

Two output files can differ only in letter case, for example
`nocloom_Clock_Gate.v` and `nocloom_clock_gate.v`. Some file systems hold such
names as one file. Before `generate` writes such files into a new directory, it
tests how the parent of that directory treats letter case. A new directory
treats letter case as its parent does.

The test looks up an entry of the parent under the name with the other letter
case. An empty parent, or one that cannot be listed, shows no entry with a
letter. Then the test uses the name of the new directory.

| Test result | Result |
| --- | --- |
| The parent keeps such names apart | All files are written |
| The parent ignores letter case | `NCL_IO_CASE` at the field that names the files. Nothing is created |
| The parent ignores letter case, shown only by the new directory | `NCL_IO_CASE` at that field. The new output directory stays empty |
| No result, because no name has a letter | The files are written as without such names. If a file meets its twin, `generate` stops with `NCL_IO_CASE` at that field. The files written before it stay, and the notes list them |

An output directory that is present gives `NCL_IO_EXISTS` before any test.
`generate` creates each file and never replaces one. `validate` does not test
directories.

## Semantic diff

```sh
build/nocloom diff examples/scale_axi_12.yaml examples/scale_axi_12_short.yaml
```

Each input can be YAML or a generated map. YAML is generated in memory without
output files. The default scope compares format version, module, definition,
ports and resource names. `--full` compares all map fields except generator.
Lists match by name, endpoint pair, link ends or attachment endpoint, as
appropriate. A map input larger than 32 MiB or nested deeper than 32 levels
produces `NCL_RESOURCE_LIMIT`.

Shorthand and its equivalent expanded definition compare equal.

Each changed field prints one line. Prefix `+` means only in the new input, and
`-` means only in the old input. A change prefix uses `~`, with old and new
values or an order change. Output follows map order and has no timestamps or
machine paths. Unrecognized input formats produce `NCL_INPUT_FORMAT` or
`NCL_DIFF_MAP`.
