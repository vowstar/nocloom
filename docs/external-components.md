# External components

An external component is logic outside the network that has two or more
endpoints of the network. A bridge with one target port and one initiator port
is an example. Such a component can keep one endpoint waiting until another
endpoint moves. `external_components` declares these waits.

NocLoom adds each declared wait to the
[dependency graph](outputs.md#dependency-graph). The declarations affect the
dependency file only. They do not affect the Verilog, the map or the bundle.
`nocloom diff` compares maps, so it reports no change of `external_components`.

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
of a wait belong to different endpoints.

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

## Requirements on the component

| Requirement | Reason |
| --- | --- |
| The definition declares every wait of the two covered kinds | An absent wait is absent from the graph |
| A wait ends when the network takes a transfer on `waits_for` | The graph has no other condition for the channel |
| The component completes each request and each response that it starts, without a wait for the network | The graph has no edge for a transfer that stops part way. This is also an [endpoint requirement](timeout-and-progress.md#shared-request-and-response-paths) |

## Buffers

A component with a buffer of whole responses can accept every response of an
initiator without a wait. Declare the buffer on the wait of that initiator's
`response`.

```yaml
      - channel: {initiator: bridge_out, direction: response}
        waits_for: {target: bridge_in, direction: response}
        buffer: {admission: reserve_before_request, release: after_awaited_transfer}
```

| Field | Value | Duty of the component |
| --- | --- | --- |
| `admission` | `reserve_before_request` | It starts a request on the initiator only after it has reserved buffer room for the whole response of that request |
| `release` | `after_awaited_transfer` | Free each response's reserved room only after the whole response arrives and the network takes the corresponding transfer on `waits_for` |

YAML requires both fields. The C++ `WaitBuffer` has these two rules as its
defaults. The buffer must hold the whole response of the largest request that
the component sends.

Before issuing an atomic AW that returns data, reserve the full R payload and
one B entry together. The buffer accepts either response first. An R or B
response still in flight keeps its own reservation. An AtomicStore requires
one B entry.

While responses wait in the buffer, the component continues to present and
complete transfers on `waits_for` without an undeclared wait.

With these duties the component accepts each response at once. The graph then
has no wait of the initiator's `response`. A new request waits for buffer room,
so the initiator's `request` waits for `waits_for` in its place.

| Declaration | Wait in the graph |
| --- | --- |
| Without `buffer` | `initiator bridge_out response` waits for `target bridge_in response` |
| With `buffer` | `initiator bridge_out request` waits for `target bridge_in response` |

A buffer on another channel is rejected, because it removes no wait there.

## Effect on the dependency file

The dependency file lists the components in `external_components`. Each wait has
an `edge`, a pair of node numbers. The edge has rule `external_wait` and points
from the `waits_for` channel to the waiting `channel`. A wait with a buffer also
has `buffer` and `removed`. `removed` is the pair of the wait that the buffer
removes, and `edge` is the wait of the initiator's request.

| Channel | Node kind |
| --- | --- |
| Initiator, `request` | `endpoint.source.req` |
| Initiator, `response` | `endpoint.source.rsp` |
| Target, `request` | `endpoint.target.req` |
| Target, `response` | `endpoint.target.rsp` |

A wait of a channel other than an initiator's request removes an endpoint
assumption of the [completion theorems](outputs.md#dependency-graph). Then
`completion.applies` is false. A wait with a buffer removes no assumption.

## Cycle report

A cycle through a declared wait sets `result.status` to `cycle`, as other
cycles do. Generation does not fail. The finding has one line for each wait of
the cycle and a last line with the fix. The first line is a declared wait. The
other lines follow in cycle order. The CLI prints these lines as notes.

In this network `cpu` reaches `bridge_in` and `bridge_out` reaches `mem`. Both
request routes take the link from switch `qa` to switch `qb`. The bridge
declares the first wait of the example above.

```text
Dependency cycle reported in nocloom_bridged.dependency.json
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
| `in external component bridge at external_components[0].waits[0]` | The declaration that gives the wait: the component and the field path |
| `in 2 request routes: bridge_out to mem, cpu to bridge_in` | The routes that give the wait, with the exact count. The initiator is first in both directions |
| `and 3 more` | The routes that the line does not list. A line lists eight routes at most |
| `request link qa -> qb` | A link of the request graph, from its sender to its receiver |
| `request output qa -> qb` | The output of switch `qa` toward `qb` |
| `read request link qa -> qb` | With [separate read and write paths](read-write-paths.md), the link of the read path. `write` names the write path |

The route names have the form of the
[route cycle report](network.md#route-cycle-report). Its limits do not apply to
these lines. Each strongly connected set of the graph with a cycle gives one
finding. Such a set is a largest set of nodes in which each node reaches every
other along waits. The finding shows the shortest cycle through the first
declared wait in that set.

| Waits of the cycle | Fix line |
| --- | --- |
| A wait on a link or a switch output, not closed by one route alone | Take every listed route of one wait off its link or output |
| One route closes the cycle, or a wait that routes give without links | Disconnect the endpoint pair of every listed route of one wait |
| Declared waits only | Change the component |

Each fix line also allows a change of the component that removes a declared
wait of the cycle. To remove the cycle above, give the two request routes
different links. With each wait of the bridge, a connection from `bridge_out`
to `bridge_in` closes a cycle along its own route. Its fix line asks to
disconnect that pair.

## Certificate

The [Lean certificate](../formal/lean/README.md) of a dependency file without a
cycle states the declared waits as `declared`, a list of node pairs.
`declared_in_table` proves that each pair is an edge of the checked table.
`declared_ranked` proves that each pair rises in rank. `declared_no_return`
proves that no chain of waits leads from the waiting channel back to the
channel that it waits for.

The certificate reads the declaration as given. It does not show that the
component keeps the declaration.

## Diagnostics

| Code | Condition |
| --- | --- |
| `NCL_EXTERNAL_COMPONENT` | An unknown or repeated endpoint, or fewer than two endpoints. A channel outside the component. A wait inside one endpoint, a wait for a transfer that the network delivers, or a repeated wait. A buffer on a channel other than an initiator's response |
| `NCL_NAME_INVALID`, `NCL_NAME_COLLISION` | An invalid or repeated component name |
