# Pipelined cycles

This page covers pipelined Wishbone admission, response order and timeout behavior.

See [Wishbone](wishbone.md) for common fields, data lanes and signal names.

Set `cycles: pipelined` on each pipelined endpoint. Only these ports have
STALL. Requests are accepted on rising edges with CYC and STB high and
STALL low. Responses terminate requests in acceptance order. STB can be
low when ACK or ERR arrives. ERR terminates one request and the sequence
continues.

| Property | Initiator port | Target port |
| --- | --- | --- |
| Capacity | `max_outstanding`, 1 to 64, inherits `transport.max_outstanding` (default 1) | `max_outstanding`, 1 to 16, default 1 |
| Full capacity | STALL is high | No new STB until a response leaves the adapter |
| Same-cycle response | The new request responds later. An older response can coincide with acceptance | ACK, ERR or enabled RTY can complete a request on its acceptance edge |
| Direction or destination change | The held request waits for earlier network responses to drain | Direction changes after earlier packet responses leave |
| Reset | STALL is high, ACK and ERR are low | CYC and STB are low |

## Initiator flow control

The initiator port holds one request before the network accepts it.
`max_outstanding` counts this request and accepted requests in the network
whose responses have not completed. Responses have no backpressure.
Dropping STB inserts a request gap. Dropping CYC abandons responses and
blocks new requests until the accepted work drains.

Initiator ACK and ERR are registered values gated by CYC. Lowering CYC
clears them through a combinational path. Include that path in timing checks.
A suppressed response is discarded.

## Target response storage

Each accepted request reserves a response slot. ACK, ERR and enabled RTY fill
slots in acceptance order. ERR and RTY fail only their own requests.
Multi-request targets reject exclusive monitors.

## Target timeout

A target timeout keeps CYC high until common reset and discards late responses.
A request already blocked by STALL remains stable until acceptance.
The target issues no new STB. Error responses on expiry follow the target
[timer rules](timeout-and-progress.md#target-timeouts).

At capacities above one, the timer counts cycles waiting on target STALL or
termination. Either an acceptance or a termination restarts the count.
The count restarts while buffered responses wait to leave.

An external classic slave connects to a pipelined target through a wrapper.
The wrapper holds its request until termination, asserts STALL while busy and
returns one response per accepted request.
An external slave can connect directly if each accepted request produces one
response, including when STB is low.
