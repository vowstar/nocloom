# Link load report fields

See [Link loads](link-loads.md) for the traffic input, transfer counts and
capacity rules. Rates are per second.

## Command output

`loads` prints the number of files it wrote. `validate --traffic` reports
that the definition and matrix are valid. Both print the same load lines.

| Line | Value |
| --- | --- |
| Network peak load | The bounds of the maximum load across the network |
| Ranked link | The selected link's name and its load bounds |
| Position | The selected link and position names and that position's load bounds |

An exact interval prints as one number. Bounded intervals show both bounds
or start with `at least` when the upper bound is unknown. If there is no
link with a known lower bound, both location lines are absent.

For example, a half-rate exit can set the network's lower bound while a
crossing ranks first. See the [capacity rules](link-loads.md#capacity).

```text
Network peak load: at least 0.8
Ranked link rsp/rsp_node0>rsp_node1: at least 0.64
Position rsp/rsp_node0>rsp_node1 crossing: at least 0.64
```

## JSON

`format` is `nocloom.link_loads` and `format_version` is 1. `module` is
the generated top name. `scope` describes the report's limits.
`_license` gives the output permission. For the fields of a numeric value,
see [value statuses](link-loads.md#exact-bounded-and-unknown-values).

| Field | Content |
| --- | --- |
| `flows` | In name order. `name`, `initiator` and `direction` identify the flow. `transactions` counts bursts, `bytes` counts their data bytes and `packets` counts bursts after splitting |
| `links` | In plan order. `link` names the link. `graph` is request or response. `carries` is reads, writes or both. `kind` is switch_link or attachment |
| Link ends | `from` and `to` name the two ends. `from_kind` and `to_kind` each give initiator, target or switch |
| Link load | `links[].load` combines the bounds across the link. `links[].peak` names the ranked position. `links[].peak_load` gives that position's bounds. Both position fields are null when no position has a known lower bound |
| `positions` | In data flow order. `side` is sender or receiver. `index` starts at zero on each side. `word_bytes` gives the word size. `clock_domain` names the clock. `half_rate` is true if a half pipe can limit the position |
| Position demand | `transfers` is the sum of `read_transfers` and `write_transfers`. `useful_bytes` counts packet data. `wasted_bytes` counts unused word bytes |
| Position capacity | `capacity` is in transfers per second. `byte_capacity` is capacity times word size. `load` divides demand by capacity |
| Position contributors | `contributors` lists `name` and `transfers` for each flow. Rank by upper transfer bound, lower bound, then name. Omit zero rates. `contributors_total` counts entries before applying the list limit |
| `crossing` | Present for a clock crossing. `kind` is async, related or edge_aligned. `depth` gives the FIFO depth, or 0 for edge-aligned. `load` uses the last sender position's transfers and the crossing's `capacity` |
| `outputs` | Switch outputs in link order. `graph`, `node` and `link` identify the output. `transfers` counts demand at its first sender position |
| Output inputs | `inputs` ranks the incoming links as for contributors. `inputs_total` counts all entries before applying the list limit. `shared` is true when two or more inputs carry demand |
| `cuts` | In matrix order. `name` identifies the cut in its `graph`. `carries` selects reads, writes or both. `nodes` are in name order and leaving `links` in plan order |
| Cut rates | `word_bytes` is the widest leaving word. `demand`, `useful_bytes`, `capacity`, `load` and `routed` follow the [cut rules](link-loads.md#cuts) |
| `initiators`, `targets` | Endpoints used by matrix flows, in plan order. `name` is the port name. `bursts` or `packets` and `bytes` are rates. `entries`, `limit`, `byte_limit` and target-only `response_storage` follow the [occupancy rules](link-loads.md#occupancy) |
| `caches`, `cache_backs` | Stages in matrix order and back initiators in plan order. See [cache stages](link-loads.md#cache-stages) |
| Cache stage fields | `name`, `front`, `back`, `front_reads`, `fills`, `read_bytes`, `write_bytes`, `entries`, `listed` |
| Cache back fields | `initiator`, `read_bytes`, `write_bytes`, `listed` |
| `peak` | `load` is the network maximum. `link` and `link_load` give the ranked link and its interval. `position` and `position_load` give its ranked position and interval. Location fields and their intervals are null when no link is ranked |

Position names are `sender/<index>`, `receiver/<index>` and `crossing`.

## CSV

The license comment precedes the header. Link and position order match the
JSON. A crossing follows the last sender position of its link. It repeats
that sender's transfers and bytes, with side `crossing`, index 0, a blank
clock domain and half rate false. It has its own capacity and load.

| Columns | Value |
| --- | --- |
| `link`, `graph`, `carries`, `kind` | Link identity |
| `side`, `index`, `word_bytes`, `clock_domain`, `half_rate` | Position identity and clock |
| `transfers_low`, `transfers_high` | Total demand bounds |
| `read_transfers_low`, `read_transfers_high` | Read demand bounds |
| `write_transfers_low`, `write_transfers_high` | Write demand bounds |
| `useful_bytes` | Useful bytes |
| `wasted_bytes_low`, `wasted_bytes_high` | Wasted bytes bounds |
| `capacity`, `byte_capacity` | Capacities when exact, otherwise empty |
| `load_low`, `load_high`, `status` | Load bounds and exact, bounded or unknown status |

CSV numbers use the same nine significant digits as the JSON decimal fields.
Each unknown bound gives an empty cell.
