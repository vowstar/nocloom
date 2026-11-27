# Timing results

Timing results are the slacks and delays that static timing analysis gives for
one generated design. The [path report](path-report.md) and the stage plan use
them in place of the `link_timing` estimates. Timing results never change the
hardware. The hardware changes when the definition gets other
[stage lists](pipes.md#stage-lists) and is generated again.

| Term | Meaning |
| --- | --- |
| Point | A stage name of the link, `sender_end` or `receiver_end` |
| Hardware link | A link of shared paths, or the write link or the read link of a configured link with separate or mixed paths |

A configured link is one entry of [graph `links`](network.md#graph-objects).
Related manuals: [Path report](path-report.md), [Pipes](pipes.md).

## Give the results

| Interface | Input |
| --- | --- |
| CLI | `--timing-results <file>` reads a [results file](#results-file) |
| CLI | `--timing-report <mode>=<file>` reads a [timing report](#timing-reports). Repeat it for each report. It needs `--timing-unit` and `--timing-design` |
| CLI | `--timing-unit ns` or `ps` is the time unit of the timing reports |
| CLI | `--timing-design <fingerprint>` names the [design](#design-fingerprint) of the timing reports as `fnv1a64:<hex>` |
| C++ | `GenerationOptions::timing_results` holds a `TimingResults` value |
| C++ | `timing_results(plan, reports, design, options)` makes that value from `TimingReport` values |
| C++ | `plan_link_stages(plan, options)` returns the definition with the planned stage lists |

`validate` and `generate` take the CLI options and check the results. With
`--path-report`, the path report shows them and plans with them. No other
output file changes. A command takes a results file or timing reports, not
both. `--timing-unit` and `--timing-design` without `--timing-report` are a
[command syntax error](cli.md), exit code 2.

The parsers `config::parse_timing_results` and `config::parse_timing_report`
read text, and `io::load_timing_results` and `io::load_timing_report` read
files. The core library reads no file.

## Design fingerprint

Results belong to one design. Its fingerprint is `fingerprints.rtl` in
`nocloom_<name>.dependency.json`. The generator compares it with the RTL
fingerprint of the definition. A difference fails with
`NCL_TIMING_RESULT_DESIGN`. Another stage list changes the RTL, so earlier
results are rejected. A change of `link_timing` alone keeps the fingerprint.

A timing report states no fingerprint, so the caller names the design. Any
register cell `nl_internal_v<number>` absent from the RTL also fails with
`NCL_TIMING_RESULT_DESIGN`, naming the first such cell and the total count.
Synthesis can name a register after any RTL name, so this check cannot catch a
report whose numbers all exist in this design.

Take the fingerprint for `--timing-design` from the dependency file of the
design that the timing analysis read. Reports of an earlier design then fail
with `NCL_TIMING_RESULT_DESIGN`.

## Results file

```text
nocloom-timing-results 1
design fnv1a64:5c1e4b7a90d2f386
unit ps
link request both merge branch
span sender 4 forward_ps=480 ready_ps=470
span receiver 8 forward_ps=310 ready_ps=290 turn_ps=305
mode func
path sender_end receiver_end setup_slack_ps=-120 hold_slack_ps=45
mode scan
path sender_end receiver_end setup_slack_ps=310
```

| Line | Meaning |
| --- | --- |
| `nocloom-timing-results 1` | The first line: the format and its version |
| `design <fingerprint>` | The design of the results. Required once |
| `unit ps` | Required once. Every time is a whole number of ps. Another unit is an error |
| `link <graph> <carries> <from> <to>` | Starts the rows of one hardware link. `graph` is `request` or `response`. `carries` is `both`, `writes` or `reads`, as in the path report. `from` and `to` name its switches |
| `span <side> <word_bytes> <items>` | Delays of one span, named as in `link_timing`. Items are `forward_ps`, `ready_ps` and `turn_ps` |
| `crossing <items>` | Delays of the span after the clock crossing. Items are `forward_ps` and `ready_ps` |
| `mode <name>` | Starts the path rows of one analysis mode. The name is an identifier |
| `path <from> <to> <items>` | Worst slack of the paths from one point of the link to another. Items are `setup_slack_ps` and `hold_slack_ps` |

Blanks separate the words of a line. An item is `name=value`. A line starting
with `#` is a comment. A delay is 0 to 1000000000, a slack is -1000000000 to
1000000000, and a row has one item or more.

A point is a stage name from `links[].stages[].name` of the path report,
`sender_end` (registers before the link) or `receiver_end` (registers after
it). Data flows from sender end to receiver end: earlier to later is a forward
path, and the opposite order is a ready path. Each span, crossing and point
pair in a mode appears once per link. No path passes a clock crossing, so both
points lie on one side of it.

## Separate read and write paths

A configured link of [shared paths](read-write-paths.md) is one hardware link,
and its `link` line says `both`. A configured link of separate or mixed paths
is a write link and a read link. Each has its own results under a `link` line
with `writes` or `reads`, and its own stage names.

```text
link request writes merge branch
mode func
path sender_end receiver_end setup_slack_ps=-120
link request reads merge branch
mode func
path sender_end receiver_end setup_slack_ps=35
```

The two links take the same planned pipes, so the plan meets the bounds of
both. `plan.links[].slack_ps` is the least slack of the two.

## Timing reports

A timing report is the text OpenSTA `report_checks` prints in `full` format.
Each path runs from its `Startpoint:` line to the next one. The reader takes
the two cell names, `Path Type:` and `slack`. Type `max` and recovery checks
count as setup, and `min` and removal checks count as hold.

Slacks round down to whole ps. Other text before the first path is an error. A
report with the line `No paths found.` alone has no path.

```sh
nocloom generate soc.yaml --out-dir out --path-report \
  --timing-report func=sta/setup.rpt --timing-report func=sta/hold.rpt \
  --timing-unit ns --timing-design fnv1a64:5c1e4b7a90d2f386
```

The RTL names each register `nl_internal_v<number>`. A cell name must keep
that name at the start of a name part. A suffix such as `_reg` or a bit index
can follow it. A cell of a clock gate has the instance name
`nl_internal_v<number>_gate` before its own name. A register that synthesis
names after a wire of the RTL is a cell of the design that no link takes.

| Cell name in a report | Register |
| --- | --- |
| `nl_internal_v412_reg[3]` | `nl_internal_v412` |
| `u_soc/u_net/nl_internal_v412_reg_3_` | `nl_internal_v412` |
| `nl_internal_v412[3]$_DFF_PN0_` | `nl_internal_v412` |
| `nl_internal_v77_gate/_3_` | The clock gate `nl_internal_v77_gate` |

Each path is placed by its two registers.

| Registers of the path | Row on the link |
| --- | --- |
| Both in stages of the link | From stage to stage |
| One in a stage, one before the link | That stage and `sender_end` |
| One in a stage, one after the link | That stage and `receiver_end` |
| One before the link, one after it | `sender_end` and `receiver_end`, when every route between the registers takes the link |

A register is before a link when its switch, endpoint or link reaches the
sending switch along the links of that graph. It is after the link when the
receiving switch reaches it. A register of the join at an end of a write link
and a read link is in the switch at that end. A path between an initiator and
a target is placed in the request graph and in the response graph. Each row
keeps the worst setup slack and the worst hold slack of its paths in one mode.

With separate or mixed paths, a register in a stage of the write link or the
read link places its paths on that link. A path between two registers outside
the two links has a route through each of them, so no row of either link has
it.

| Summary field | Content |
| --- | --- |
| `unknown_registers` | Cell names that are not register names of a generated design and no port of the design. Their paths are not placed |
| `unplaced_paths` | The number of paths that no link takes, such as a path inside an endpoint or from a port |
| `unplaced_failures` | Each unplaced path with a negative slack: its mode, its two cells, its check and its worst slack |

## Plan with results

| Result | Effect |
| --- | --- |
| A `span` or `crossing` delay | Replaces the estimate of the same field |
| The setup slack of a path | Scales the estimates of the spans between its two points |
| A hold slack | Listed in the report. It decides no stage |

The plan takes the worst setup slack of a pair of points over all modes. It
checks that slack against one period for each clock domain, the period that
`link_timing` gives. When the modes have different clock periods, give the
shortest. The table gives the rule for each pair of points.

| Step | Rule |
| --- | --- |
| Slack | The worst setup slack of the pair over all modes |
| Bound | The period for a path inside the link. For a path through an end, the allowance of that end and direction. A path through both ends uses the `through` allowance |
| Link delay | The bound minus the slack, and 0 or more |
| Fixed delays | `launch_ps` for a pipe at the first point and `capture_ps` for a pipe at the second. A pass delay for each pipe between them. Each span delay from a `span` row |
| Plan path | A row whose two points are ends, pipes or the clock crossing is a path of the plan. Its link delay minus the fixed delays goes to its other spans in the proportion of their estimates. The path then has the slack of the row in the plan |
| Part of a path | A row with a point in an adapter covers a part of a path of the plan, so its link delay is a least delay. When its spans add up to less, the spans that no plan path set grow by the difference, in the proportion of their estimates |
| Largest value | A span on two plan paths takes the larger share. A span on two parts takes the larger growth. Its `turn_ps` estimate grows by the larger factor of its two directions |
| Whole ps | The shares are whole ps and add up exactly |

A path through an end also runs in a switch. The rule gives the switch the part
of the period that the allowance leaves, and gives the rest of the path delay
to the link.

A path with a point in an adapter passes the span of that adapter. A row scales
nothing when its two points are in one stage. It also scales nothing when its
path lacks a bound, a stage delay or a span estimate. The same applies when the
estimates on its path add up to 0.

Take a link with six spans of 100 ps and a `through` allowance of 700 ps. The
row `path sender_end receiver_end setup_slack_ps=-500` gives the link 1200 ps on
the path. Each span takes 200 ps, and the path has a slack of -500 ps in the
plan. The planner then works on these delays and bounds as the
[path report](path-report.md#plan) describes. It plans each link that has a
`link_timing` entry, and puts registers on each failing path that has delay in
the link. When the link has no delay on a failing path, no stage of this link
can change the path.

| Step | Action |
| --- | --- |
| 1 | Generate the design. Run synthesis and timing analysis on it |
| 2 | Generate again with the results and `--path-report`. Read `plan` and `timing_results.failures` |
| 3 | Copy `stages` of each `plan.links` entry into that link of the definition and generate. This design has a new fingerprint |
| 4 | Analyse the new design and give its results. Rows with the same points show the new slack |

## Report fields

| Field | Content |
| --- | --- |
| `links[].result_paths` | The path rows of the hardware link with `mode`, `from`, `to`, `setup_slack_ps` and `hold_slack_ps`. An absent slack is `null` |
| `links[].timing.source` | `estimate`, `results` or `mixed`. It tells where the span delays of the link come from |
| `links[].timing.span_delays` | For a link with results: `span`, `signal`, `estimate_ps`, `delay_ps` and `source` of each delay. The source is `estimate`, `result` or `scaled` |
| `links[].timing.paths[].results` | The slacks of the row with the same two points, for each mode. `null` when the results have no such row |
| `timing_results.design`, `timing_results.modes` | The fingerprint and the mode names |
| `timing_results.failures` | Every row with a negative slack: `link`, `mode`, `from`, `to`, `check` and `slack_ps`. `link` is the name of the hardware link in `links[].link`. The check is `setup` or `hold` |
| `timing_results.unknown_registers`, `unplaced_paths` | The summary of the timing reports |
| `timing_results.unplaced_failures` | The unplaced paths with a negative slack: `mode`, `from`, `to`, `check` and `slack_ps` |

A report without timing results has none of these fields.

## Diagnostics

| Diagnostic | Condition |
| --- | --- |
| `NCL_TIMING_RESULT` | A fault in the results text or in a timing report, at its line and column. A link, position, stage or mode that the design or the results do not have. A `carries` word that the configured link does not have. A repeated row, a row without a value, a value out of range, or a path across a clock crossing |
| `NCL_TIMING_RESULT_DESIGN` | The results are of a design with another fingerprint, or a timing report names a register that the design does not have |
