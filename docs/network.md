# Network

Requests and responses travel through separate directed graphs. Without
`topology`, NocLoom generates one switch per direction from connectivity. With
`topology`, you declare the physical graphs and their endpoint attachments.

The C++ [mesh helper](library.md#mesh-topology-helper) builds these graphs and
explicit routes from grid dimensions and endpoint coordinates, X then Y or
Y then X per graph. See
[read and write paths](read-write-paths.md) for separate graphs and
[link parity](link-parity.md) for link parity.

## Connectivity

`connectivity: all` connects every initiator and target pair. A mapping form
lists the targets each initiator can reach.

Initiator `route_classes` and target `flows` split an endpoint's traffic for
route selection. `source_path` is the zero-based route class index of an
initiator, and `target_path` is the zero-based target flow index of a target.
A flow pair is one route class of an initiator and one target flow of a target.
Each YAML row lists target names or objects with `target`, optional
`source_path` and optional `target_path`. C++ uses `ConnectivityEntry` with
`source`, `target`, optional `source_path` and optional `target_path`. See
[endpoint flows](#endpoint-flows).

Every initiator and target must occur in at least one admitted pair. Duplicate
pairs are rejected unless they select distinct flow pairs. Omitting
`source_path` admits every route class, and omitting `target_path` admits every
target flow of that endpoint.

In `topology.routes`, each omitted index instead defaults to 0. An unconnected
pair gets an error response even when the physical graph has a route.

## Graph objects

Each of `topology.request` and `topology.response` contains:

| List | Entry fields | Meaning |
| --- | --- | --- |
| `nodes` | `name`, optional `clock_domain`, `transport_word_bytes`, `arbitration` | 1 to 128 switches |
| `links` | `from`, `to`, optional `transport_word_bytes`, `pipeline`, `sender_pipeline`, `stages` | Directed switch links |
| `entries` | `endpoint`, `node`, optional `pipeline` | Endpoints that send packets into this graph |
| `exits` | `endpoint`, `node`, optional `pipeline` | Endpoints that receive packets from this graph |

Requests enter at initiators and exit at targets. Responses reverse the roles.
Node names are local to each graph. Each endpoint attaches once per graph.
Links join distinct nodes and appear once. Word overrides use 4, 8, 16, 32, 64
or 128 bytes, the sizes of the link adapters.

In a clocked graph, every node names a declared clock domain. A link between
domains receives the crossing configured for that directed domain pair. See
[clocks and resets](clocks-and-resets.md).

## Routes

`topology.routes` entries contain:

| Field | Meaning |
| --- | --- |
| `initiator`, `target` | Endpoint names |
| `source_path`, `target_path` | Route class index and target flow index, default 0 |
| `request` | Node names from the initiator attachment to the target attachment |
| `response` | Node names from the target attachment to the initiator attachment |

Each route follows declared directed links. At least one direction is explicit.
An omitted direction must have one unique route. Each connected flow pair
requires its own explicit entry or a unique inferred route. An ambiguous
inferred route is rejected.

A physical graph can contain cycles. A route can revisit a node only through
another link. NocLoom rejects routes that form a cycle of waits. See
[route cycle report](#route-cycle-report). Routes remain fixed during
operation. See [explicit routes](../examples/explicit_routes.yaml).

## Route cycle report

NocLoom rejects a cycle of waits with `NCL_SWITCH_ROUTE_CYCLE`. See
[wait checks](#wait-checks) for all four wait scopes.

| Term | Meaning |
| --- | --- |
| Wait | Two successive links of a route. A packet that holds the first link waits for the second link |
| Cycle | A closed chain of waits. Each wait ends on the link that starts the next wait |
| Contributor | A route that takes both links of a wait, the second directly after the first |

NocLoom examines the request graph and the response graph separately. Each
graph carries one route per connected flow pair. A flow pair without an
explicit route takes its unique inferred route ([routes](#routes)). Each
reported cycle produces one diagnostic at `topology.request.links` or
`topology.response.links`, with one note per wait in cycle order. Request
diagnostics come before response diagnostics.

In this one-way ring of four nodes, `n0` to `n3`, all pairs connect.
Each initiator and target attaches to the node with its number.

```text
NCL_SWITCH_ROUTE_CYCLE [topology.request.links]: Routes chain the links of the cycle n0 -> n1 -> n2 -> n3 -> n0; no deadlock claim is made
note: n0 -> n1 waits for n1 -> n2 in 3 request routes: s0 to t2, s0 to t3, s3 to t2
note: n1 -> n2 waits for n2 -> n3 in 3 request routes: s0 to t3, s1 to t0, s1 to t3
note: n2 -> n3 waits for n3 -> n0 in 3 request routes: s1 to t0, s2 to t0, s2 to t1
note: n3 -> n0 waits for n0 -> n1 in 3 request routes: s2 to t1, s3 to t1, s3 to t2
```

The CLI prints the file, line and column of the links list before the code.
A cycle of waits alone does not establish a deadlock.

| Part of a note | Meaning |
| --- | --- |
| `n0 -> n1 waits for n1 -> n2` | The held link, then the next link |
| `in 3 request routes` | The number of contributors of the wait. The number is exact when the note lists fewer. The direction is `request` or `response` |
| `s0 to t2` | A contributor. The initiator is first in both directions. Explicit and inferred routes have the same form |
| `s0 flow 1 to t2` | A contributor with a route class or target flow index. An endpoint with one class or flow omits the index |
| `and 97 more` | The number of contributors that the note does not list |

To break a cycle, remove all contributors of one wait. Use `topology.routes`
to reroute each flow pair around the wait, or disconnect the pair.
The smallest contributor count gives the fewest flow pairs to change for this
cycle. The graph determines which alternative paths are available.

| Item | Order |
| --- | --- |
| Cycle name | The node list in the message. It starts with the link that is first in byte order, by `from` and then by `to` |
| Cycles | The cycle with the fewest links is first. Cycles of equal length follow the byte order of their names |
| Notes | The order of the waits around the cycle, from the first link of the name |
| Contributors | The byte order of their names. `t10` is before `t2` |

The report does not depend on declaration order. The CLI takes both limits in
`validate` and `generate`. In C++ both are members of `ValidationOptions`.

| CLI option | Member | Default | Values |
| --- | --- | --- | --- |
| `--cycle-limit` | `cycle_limit` | 4 | The cycles reported for each direction, 1 to 1024. 0 and values above 1024 are rejected with `NCL_VALIDATION_OPTION` |
| `--contributor-limit` | `contributor_limit` | 8 | The contributors listed in each note. 0 lists all contributors |

The report takes at most one extra cycle in report order per direction to check
for truncation. If it finds one, the last diagnostic for that direction gets a
note such as `more request cycles are present; the cycle limit is 4`. The note
gives only the direction and the limit. A limit in range affects only the
report. Validation and generated artifacts are independent of that limit.

A route that takes a link twice forms a cycle from its own waits. A link from a
node to itself is also rejected with `NCL_SWITCH_ROUTE_CYCLE`. Its message
starts with `The link of the cycle`, and it has no notes.

## Endpoint flows

A [full AXI](protocols.md) initiator can declare named `route_classes`.
`source_path` is the declaration index, starting at zero. `default_class` must
name a declared class and receives every ID outside `id_ranges`. It can name a
class at any declaration index. Each range has inclusive integer `first` and
`last` endpoints and a `class` name.

Ranges of different classes must not overlap. Adjacent or overlapping ranges of
the same class merge during generation. Class declaration order does not set a
matching priority.

```yaml
route_classes: [ordinary, express]
default_class: ordinary
id_ranges:
  - {first: 4, last: 7, class: express}
  - {first: 12, last: 12, class: express}
```

Every declared class must receive at least one ID, with at most 32 classes
(five bits, capped by available ID values) and no per-class range limit. A
zero-bit ID allows only one class. Without `route_classes`, the source has one
direct class. All classes share the endpoint's ports, capacity and ID ordering.
The captured AW or AR ID selects the class without waiting for a queue or
capacity. W, every burst packet and its responses keep that class.

A target flow is a numbered traffic stream at a target (`flows`, 1 to 32, five
bits). Each target flow needs at least one mapping with `flow`. APB, AHB and
AXI4-Lite targets have one port set per flow. Full AXI targets carry the flow
in AxID. See [target identifiers](transactions.md#target-identifiers).

## Mirrored response graph

`response: mirror` reverses request links and swaps their sender and receiver
pipes. It retains node names, widths, clocks and order, and exchanges entries
with exits. It does not copy node arbitration or stage lists.

The object form `response: {mirror: ...}` accepts `rename_suffix` and
`link_overrides`. `rename_suffix` has `from` and `to`, and every request node
must have that suffix. An override selects one mirrored link by response node
names. It can replace width, `pipeline`, `sender_pipeline` or `stages`. Unknown,
duplicate, empty and redundant overrides are rejected.

See the [short topology example](../examples/scale_axi_12_short.yaml).

## Connectivity validation and misses

`connectivity` is required even for a single pair, with C++ callers setting all
pairs or a list. Unknown endpoints, `all` with entries, out-of-range
`source_path` or `target_path`, and routes for unconnected pairs are rejected.
Each admitted target flow needs a mapping base below its initiator's address
limit. Every aligned mapping block must be reachable by at least one connected
initiator. Connectivity order does not affect generation, and the map lists
admitted pairs with each route's `source_path` and `target_path`.

Misses that one initiator sends to a target go to the target flow of its
[miss route](address-map.md#default-target-behavior). A miss keeps the route
class of its AxID in both directions, so it stays in order with mapped
requests of the same AxID. A class that does not reach that target flow uses
the lowest-numbered class that reaches it. With target logs, an answer can
take the response path of that class if the initiator reaches one flow of a
target with several flows. The answers still arrive in order.

## Route and word behavior

Every node and link must carry a route, and attachments must be known and
unique. Each `request` and `response` node list must be nonempty and join its
endpoint attachments. One flow pair takes at most one route entry, with
independent request and response paths. A route cannot take a link twice. An
unused physical cycle is accepted when no route continues around it
([route cycle report](#route-cycle-report)).

Without a link override, NocLoom selects the narrower endpoint word that still
carries the slower endpoint's bandwidth. Endpoint bandwidth is word bytes
divided by clock period. Same-domain endpoints, or endpoints without both
periods, use the narrower word. Conversions precede a crossing in the sender and
follow it in the receiver.

Write beats gather until a word fills, the packet ends or address progression
stops at FIXED or the WRAP container end. Narrowing sends successive portions of
each word. Packing requires full-word beats or a target that accepts several
beats per transfer word. See [response gathering](interface-timing.md#shared-response-words).

For 64-byte and 128-byte constraints, see
[wide transport words](width-conversion.md#wide-transport-words).

## Wait checks

See [dependency checks](dependency-checks.md) for coverage.

| Scope | Result | Diagnostic or artifact |
| --- | --- | --- |
| Route link cycles in one graph | Rejects | `NCL_SWITCH_ROUTE_CYCLE`, [route cycle report](#route-cycle-report) |
| Declared waits of external components with routes | Rejects | `NCL_COMPONENT_WAIT_CYCLE`, [rejected cycles](external-components.md#rejected-cycles) |
| Hardware wait graph | Rejects | `NCL_DEPENDENCY_CYCLE`, [dependency checks](dependency-checks.md) |
| Planned resource obligations (including clock crossings) | Rejects (internal check) | `NCL_RESOURCE_CYCLE`, [diagnostics](diagnostics.md#diagnostics) |

## Related topics

See [Link pipes](pipes.md#link-pipes), [stage lists](pipes.md#stage-lists) and
[Arbitration](arbitration.md#arbitration).
