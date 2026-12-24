# External components

An external component is logic outside the network that has two or more
endpoints of the network. A bridge with one target port and one initiator port
is an example. Such a component can keep one endpoint waiting until another
endpoint moves. `external_components` declares these waits.

NocLoom adds each declared wait to the
[dependency graph](outputs.md#dependency-graph) and rejects cycles through
declared waits during validation and generation. Declarations do not affect the
Verilog, the map or the bundle. `nocloom diff` compares maps, so it reports no
change of `external_components`.

## Declaration

This bridge takes requests on `bridge_in` and sends them on `bridge_out`.

```yaml
external_components:
  - name: bridge
    initiators: [bridge_out]
    targets: [bridge_in]
    waits:
      - channel: {target: bridge_in, direction: request}
        waits_for: {initiator: bridge_out, direction: request}
      - channel: {initiator: bridge_out, direction: response}
        waits_for: {target: bridge_in, direction: response}
```

| Field | Meaning | Rule |
| --- | --- | --- |
| `name` | Component name | Required. A unique identifier |
| `initiators` | Initiators of the network that the component drives | Names of `initiators` entries |
| `targets` | Targets of the network that the component answers | Names of `targets` entries |
| `waits` | The waits between these endpoints | Optional. Each entry has `channel`, `waits_for` and an optional [`buffer`](#buffers) |
| `channel` | The channel that waits | One of `initiator` or `target`, and `direction` |
| `waits_for` | The channel that must move first | An initiator with `request`, or a target with `response` |
| `direction` | `request` or `response` | Required |

A component has two or more endpoints. An endpoint belongs to one component at
most. The target of the [error log registers](error-logging.md) belongs to the
network and to no component. In C++, `Definition::external_components` holds
`ExternalComponent` entries with `ComponentWait`, `EndpointChannel` and
`WaitBuffer` members.

See the [bridge example](../examples/external_bridge.yaml).

## Channels

A channel is one direction of one endpoint.

| Channel | Transfers | Component |
| --- | --- | --- |
| Initiator, `request` | Requests with their write data, into the network | Sends |
| Initiator, `response` | Responses, out of the network | Receives |
| Target, `request` | Requests with their write data, out of the network | Receives |
| Target, `response` | Responses, into the network | Sends |

## Waits

A wait states that the component can keep `channel` without a transfer until
the network takes a transfer on `waits_for`.

| `channel` | What the component does while it waits |
| --- | --- |
| A channel on which it receives | It does not accept the next transfer |
| A channel on which it sends | It does not start the next transfer |

`waits_for` is always a channel on which the component sends. The two channels
of a wait belong to different endpoints. A wait cannot be declared twice.

The bridge above has two waits. It accepts no request on `bridge_in` until the
network takes its request on `bridge_out`. It accepts no response on
`bridge_out` until the network takes its response on `bridge_in`.

## What the graph covers

| Wait of the component | In the graph |
| --- | --- |
| It does not accept a transfer until the network takes a transfer that it sends | Yes, when declared |
| It does not start a transfer until the network takes another transfer that it sends | Yes, when declared |
| It waits for the network to deliver a request or a response | No. The declaration is rejected |
| It stops a request or a response that it has started | No. See the requirements below |
| A wait between the two directions of one endpoint | No. The graph has the waits of each endpoint's protocol |
| A wait that the definition does not declare | No |

A target port often answers only after a request of the component's own
initiator port is answered. Declare this as a wait of the target's `response`
for the initiator's `request`. The graph then follows that request through the
network to its response.

## Reads of several transfers

A full AXI target takes each read packet as one burst. Every other target
takes one transfer at a time. A read packet longer than one transfer becomes
several transfers there, for example an AXI burst at an AXI4-Lite or APB
target, or a 64-bit read at a 32-bit one. With `fixed_bursts: single`, each
beat of a FIXED burst is one transfer. TL-UH messages are naturally aligned, so
an unaligned read can take several. The data returns as one response
packet. The packet keeps every link and output of its response path, and the
response port of its initiator, from its first word to its last.

Between two of these transfers the component can wait as its declaration
states. A response that needs one of the places then waits too. The graph has
this wait. A declared wait on either channel of such a target also applies to
each place of the response path of the read where one of these responses can
be behind the packet.

| Response behind the packet | Condition |
| --- | --- |
| To another initiator | Its route passes the same link or output |
| A write response to the same initiator | The initiator has `max_outstanding` above 1, and its write responses return on the same path as its read data |
| A read response to the same initiator from another target | The initiator has `max_outstanding` above 1 and an ID port |

The dependency file has an `external_wait` edge from `waits_for` to each such
link or output. A cycle through one of them is rejected like any other. Its
note names the read, and the fix line lists what applies.

```text
note: response link sw -> cpu waits for initiator bridge_out request in a read of target bridge_in by initiator cpu that takes several transfers and keeps this path between them, external component bridge at external_components[0].waits[0]
note: Fix: limit the read packets of cpu at bridge_in to one transfer with transport.packet_limits, set max_outstanding of cpu to 1, or change the component so that a declared wait of this cycle does not exist.
```

| Change | Effect |
| --- | --- |
| A [packet limit](packets.md#bounded-packets) of one target word for the pair | Each packet is one transfer. A full AXI initiator as wide as the target or narrower can have it. It does not cut FIXED bursts at a target with `fixed_bursts: single`. It also does not cut narrow reads that start inside a word at an AHB target or a TL-UL target with one context. The check ignores the limit there |
| `max_outstanding: 1` on the initiator | No second response of this initiator exists. It helps when no other initiator shares the path |
| `len_width: 0` on an AXI initiator that is no wider than the target | Each read is one transfer. An initiator whose protocol has no bursts needs no change |

## Requirements on the component

| Requirement | Reason |
| --- | --- |
| The definition declares every wait of the two covered kinds | An absent wait is absent from the graph |
| A wait ends when the network takes a transfer on `waits_for` | The graph has no other condition for the channel |
| The component completes each request and each response that it starts, without a wait for the network | The graph has no edge for a transfer that stops part way. This is also an [endpoint requirement](timeout-and-progress.md#shared-request-and-response-paths) |

## Buffers

A component with a buffer of whole responses can accept every response of an
initiator without a wait. Declare `buffer` on the wait of that initiator's
`response`.

```yaml
      - channel: {initiator: bridge_out, direction: response}
        waits_for: {target: bridge_in, direction: response}
        buffer: {admission: reserve_before_request, release: after_awaited_transfer}
```

YAML requires `admission: reserve_before_request` and
`release: after_awaited_transfer`. The C++ `WaitBuffer` sets both as defaults.
See [external component buffers](external-component-buffers.md) for the four
buffer duties, the `min_bytes` and `min_write_responses` capacity of each
protocol and the proof scope.

The component must accept each response at once. A data-returning atomic AW
requires the full R payload and one B entry to be reserved together.
The buffer moves the response wait to the initiator's request.
A buffer on any other channel is rejected.

| Declaration | Wait in the graph |
| --- | --- |
| Without `buffer` | `initiator bridge_out response` waits for `target bridge_in response` |
| With `buffer` | `initiator bridge_out request` waits for `target bridge_in response` |

## Effect on the dependency file

The dependency file lists the components in `external_components`. Each wait has
an `edge`, a pair of node numbers. The edge has rule `external_wait` and points
from `waits_for` to the waiting `channel`. A wait with a buffer also has
`buffer`, [`min_bytes`](external-component-buffers.md#minimum-capacity),
`min_write_responses`. When the graph moves the wait to the initiator's
request, `removed` gives the original response edge and `edge` gives the
request edge.

| Channel | Node kind |
| --- | --- |
| Initiator, `request` | `endpoint.source.req` |
| Initiator, `response` | `endpoint.source.rsp` |
| Target, `request` | `endpoint.target.req` |
| Target, `response` | `endpoint.target.rsp` |

A wait of a channel other than an initiator's request removes an endpoint
assumption of the [completion theorems](outputs.md#dependency-graph). Then
`completion.applies` is false. A wait moved to an initiator's request leaves
the completion assumptions intact.

## Rejected cycles

A cycle in the [endpoint-level view](outputs.md#dependency-graph) through a
declared component wait fails validation and generation with
`NCL_COMPONENT_WAIT_CYCLE`. No output directory is created. The CLI exits with
status 1 and prints the file, line and column of the first declared wait in the
cycle. Notes follow in cycle order and end with a fix line.

In this network `cpu` reaches `bridge_in` and `bridge_out` reaches `mem`. Both
request routes take the link from switch `qa` to switch `qb`, and the bridge
declares the first wait of the example above.

```text
bridged.yaml:23:9: NCL_COMPONENT_WAIT_CYCLE [external_components[0].waits[0]]: Declared waits and network routes form a cycle
note: target bridge_in request waits for initiator bridge_out request in external component bridge at external_components[0].waits[0]
note: request link qb -> bridge_in waits for target bridge_in request in 1 request route: cpu to bridge_in
note: request output qb -> bridge_in waits for request link qb -> bridge_in in 1 request route: cpu to bridge_in
note: request link qa -> qb waits for request output qb -> bridge_in in 1 request route: cpu to bridge_in
note: request output qa -> qb waits for request link qa -> qb in 2 request routes: bridge_out to mem, cpu to bridge_in
note: request link bridge_out -> qa waits for request output qa -> qb in 1 request route: bridge_out to mem
note: initiator bridge_out request waits for request link bridge_out -> qa in 1 request route: bridge_out to mem
note: Fix: take every listed route of one wait off its link or output, or change the component so that a declared wait of this cycle does not exist.
```

| Part of a line | Meaning |
| --- | --- |
| `target bridge_in request waits for initiator bridge_out request` | The object that waits, then the object that it waits for |
| `in external component bridge at external_components[0].waits[0]` | The component name and field path of the wait |
| `in 2 request routes: bridge_out to mem, cpu to bridge_in` | The contributing routes of the wait, with the exact count. The initiator is first in both directions |
| `and 3 more` | Omitted routes past `ValidationOptions::contributor_limit` (`--contributor-limit`, default 8, 0 lists all) |
| `request link qa -> qb` | A link of the request graph, from sender to receiver |
| `request output qa -> qb` | The output of switch `qa` toward `qb` |
| `read request link qa -> qb` | With [separate read and write paths](read-write-paths.md), the link of the read path. `write` names the write path |

Each strongly connected set of the endpoint-level view with a cycle gives one
diagnostic in order of its first declared wait. Such a set is a largest set of
nodes where each node reaches every other along waits. The diagnostic shows the
shortest cycle through that wait. `ValidationOptions::cycle_limit`
(`--cycle-limit`, default 4) limits the sets reported and appends
`and 1 more cycle of declared waits` or `and N more cycles of declared waits` on
the last diagnostic. Route names use the form of the
[route cycle report](network.md#route-cycle-report).

| Waits of the cycle | Fix line |
| --- | --- |
| A wait on a link or a switch output, not closed by one route alone | Take every listed route of one wait off its link or output |
| One route closes the cycle, or a wait that routes give without links | Disconnect the endpoint pair of every listed route of one wait |
| Declared waits only | Change the component |

Each fix line also allows changing the component to remove a declared wait of
the cycle. Giving the two request routes different links removes the cycle
above. A connection from `bridge_out` to `bridge_in` closes a cycle along its
own route, so its fix line asks to disconnect that pair.

The check is conservative and rejects a few networks that cannot stop. To pass,
remove one wait of the listed cycle. The notes name the settings that do this.

## Certificate

The [Lean certificate](../formal/lean/README.md) of a dependency file without a
cycle states the declared waits as `declared`. `declared_in_table`,
`declared_ranked` and `declared_no_return` prove that each wait is ranked in the
table with no return path. `endpoint_view_closed` proves that no edge crosses
between the endpoint-level view and the hardware wait graph, and
`endpoint_view_acyclic` certifies the endpoint-level view from those ranks.

The certificate reads the declaration as given. It does not check that the
external component keeps its declaration.

## Diagnostics

| Code | Condition |
| --- | --- |
| `NCL_COMPONENT_WAIT_CYCLE` | Declared waits and network routes form a cycle |
| `NCL_EXTERNAL_COMPONENT` | An unknown or repeated endpoint, or fewer than two endpoints. A channel outside the component. A wait inside one endpoint, for a transfer that the network delivers, or declared twice. A buffer on a channel other than an initiator's response |
| `NCL_NAME_INVALID`, `NCL_NAME_COLLISION` | An invalid or repeated component name |
