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
| `waits` | The waits between these endpoints | Optional. Each entry has `channel` and `waits_for` |
| `channel` | The channel that waits | One of `initiator` or `target`, and `direction` |
| `waits_for` | The channel that must move first | An initiator with `request`, or a target with `response` |
| `direction` | `request` or `response` | Required |

A component has two or more endpoints. An endpoint belongs to one component at
most. The target of the [error log registers](error-logging.md) belongs to the
network and to no component. In C++, `Definition::external_components` holds
`ExternalComponent` entries with `ComponentWait` and `EndpointChannel` members.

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

## Effect on the dependency file

The dependency file lists the components in `external_components`. Each wait has
an `edge`, a pair of node numbers. The edge has rule `external_wait` and points
from the `waits_for` channel to the waiting `channel`.

| Channel | Node kind |
| --- | --- |
| Initiator, `request` | `endpoint.source.req` |
| Initiator, `response` | `endpoint.source.rsp` |
| Target, `request` | `endpoint.target.req` |
| Target, `response` | `endpoint.target.rsp` |

A cycle through a declared wait sets `result.status` to `cycle`, as other
cycles do. Generation does not fail. To remove the cycle, give the routes into
the component and the routes out of it different links. With each wait of the
bridge above, a connection from `bridge_out` to `bridge_in` gives a cycle.

A wait of a channel other than an initiator's request removes an endpoint
assumption of the [completion theorems](outputs.md#dependency-graph). Then
`completion.applies` is false.

## Diagnostics

| Code | Condition |
| --- | --- |
| `NCL_EXTERNAL_COMPONENT` | An unknown or repeated endpoint, or fewer than two endpoints. A channel outside the component. A wait inside one endpoint, for a delivery or repeated |
| `NCL_NAME_INVALID`, `NCL_NAME_COLLISION` | An invalid or repeated component name |
