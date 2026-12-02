# External component buffers

A `buffer` field on an initiator's `response` wait in
[external components](external-components.md#buffers) declares the four
buffer duties below. The same contract applies to initiators with AWATOP.

## Buffer duties

| Duty | Rule |
| --- | --- |
| Capacity | The buffer holds at least `min_bytes` of read response payload and at least `min_write_responses` write response entries for that initiator. That covers the whole response of the largest read and one write response that the component can receive |
| Admission | Before sending a request, the component reserves room for its whole response. A data-returning atomic AW reserves the full R payload and one B entry together (`admission: reserve_before_request`) |
| Release | The component frees room only after the response arrives and the network takes the awaited transfer on `waits_for` (`release: after_awaited_transfer`) |
| Completion | While responses wait in the buffer, the component continues to present and complete transfers on `waits_for` without an undeclared wait |

Under these duties, every arriving read or write response on the initiator port
finds reserved room in the buffer. The initiator's `response` channel never
waits, and new requests wait for buffer room instead.

## Minimum capacity

NocLoom computes `min_bytes` and `min_write_responses` from the initiator port's
protocol, access direction, data width and burst length fields. It writes both
beside `buffer` in the [dependency file](outputs.md#dependency-format). There is
no user field for buffer size.

Only AXI initiators accept `access: read_only` or `access: write_only`. See
[endpoint ports](protocols.md#endpoint-ports) and
[TileLink limits](tilelink.md#configuration-limits). APB, AHB, Wishbone and
TileLink initiators are always read-write.

| Initiator port | `min_bytes` | `min_write_responses` |
| --- | --- | --- |
| AXI3, AXI4, AXI5, ACE5-Lite (`read_write`) | `min((data_width / 8) * 2^len_width, 4096)` (default `len_width` is `4`) | `1` |
| AXI3, AXI4, AXI5, ACE5-Lite (`read_only`) | `min((data_width / 8) * 2^len_width, 4096)` (default `len_width` is `4`) | `0` |
| AXI3, AXI4, AXI5, ACE5-Lite (`write_only`) | `0` | `1` |
| AXI4-Lite (`read_write`) | `data_width / 8` | `1` |
| AXI4-Lite (`read_only`) | `data_width / 8` | `0` |
| AXI4-Lite (`write_only`) | `0` | `1` |
| APB3, APB4, APB5 | `data_width / 8` | `1` |
| Wishbone classic and pipelined | `data_width / 8` | `1` |
| TL-UL, TL-UH | `max_transfer_bytes` of the port | `1` |
| AHB-Lite, AHB5 | `min((data_width / 8) * 16, 1024)` | `1` |

`min_bytes` uses the initiator port's own width, not the width of any target
port. For a 32-bit read-write AXI4 initiator with `len_width: 8`, `min_bytes` is
`1024` (256 beats of 4 bytes) and `min_write_responses` is `1`. For a 32-bit
AXI3 initiator (`len_width: 4`), `min_bytes` is `64` and `min_write_responses`
is `1`.

AtomicLoad, AtomicSwap and AtomicCompare return both R data and B. Before
issuing AW, reserve enough room for every R beat and one B entry, whichever
response arrives first. A shared buffer must hold both reservations at once.
An AtomicStore reserves one B entry.
B room alone does not satisfy the buffer declaration for an AW that returns R.

## Proof scope

`GenericNoC/ComponentBuffer.lean` in the
[Lean model](../formal/lean/README.md) proves that a compliant buffer fits every
arriving read or write response. The single-response admission steps reserve
one kind of storage. The atomic step reserves both and allows R and B to
arrive independently. `Step.release` retires an arrived response.

The counterexamples cover missing reservation, reservation released before
arrival, insufficient capacity and an atomic admission that checks only B
room while R storage is full. NocLoom uses the buffer declaration as input.
The proof covers the buffer model.
