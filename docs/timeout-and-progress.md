# Progress and target timeouts

## Shared request and response paths

A started write burst holds the initiator request path until its last W beat.
The initiator's reads cannot pass that unfinished write. A read response keeps
its output until the packet ends or an interleaving segment ends. APB, AHB and
AXI4-Lite targets serve directions in arrival order.

| Endpoint | Required behavior |
| --- | --- |
| Initiator | Deliver every W beat after starting a write. W must not wait for its own read response |
| Initiator | Accept R in finite time. R acceptance must not wait for B |
| Target | Accept W in finite time. W acceptance must not wait for its own read completion |
| Initiator | Supply every accepted write burst without depending on responses from other transactions |
| DMA | Buffer the whole write burst before its first W beat when its data comes from reads |
| Consumer | Accept responses without waiting for a later address or data handshake |
| Target | Eventually complete every accepted transfer |

Violations can stop the network until reset.

Completed read beats forward without waiting for the whole burst. A stopped R
consumer can block shared response paths.

Separate read and write paths keep fewer of these requirements. See
[progress requirements](read-write-paths.md#progress-requirements).

## Endpoint progress duties

A component that has both target and initiator ports can keep one port waiting
for another. Declare these waits as [external components](external-components.md).
The dependency graph has only the declared waits.

Unlimited backpressure provides no cross-initiator progress bound. A waiting
ordering key or full ID table holds later requests, and a busy target can occupy
shared request switches. A packet waiting for a
[split credit](packets.md#split-packet-limit)
can also hold later requests on its path. A
stalled multibeat R can block B behind it. When R is stalled, read data can
occupy the initiator stage and the response
buffers on its path. A target's return queue, [APB back-to-back
accesses](dedicated-targets.md#apb-target-transfer-details) and optional
pipes affect how many beats the path can accept.

A wider initiator can additionally hold a partly gathered beat. AHB can hold two
read responses, and explicit graphs can add storage. Timeouts count target
waits, not consumer stalls. Common reset cancels all upstream and target state.

## Target timeouts

`timeout` contains `cycles` and optional `on_expiry`. `cycles` is an integer
from 16 to 1048576. The lower bound of 16 avoids false expiry under ordinary
single-beat handshakes, pipeline stages or short backpressure. The maximum uses
the full range of a 20-bit counter that starts at zero. `on_expiry` is `report`
or `error`, and defaults to `report`. APB2 targets reject timeouts.

Each watchdog counts consecutive target clock cycles with a transfer waiting
for the target. A cycle without a target wait restarts the count. A target
whose clock stops cannot report expiry.

| Target | Cycles that count |
| --- | --- |
| APB3, APB4, APB5 | ACCESS with PSEL and PENABLE high and PREADY low |
| Classic Wishbone | CYC and STB high without ACK, ERR or an enabled RTY |
| Pipelined Wishbone | STALL high during a request, or an accepted request without ACK, ERR or an enabled RTY |
| AHB | HREADY low with an address or data phase still on the bus, or with a transfer ready to replace BUSY |
| [Full AXI](protocols.md) | AW, W or AR valid without READY. B missing after AW and the last W handshake, or R missing after AR, while the adapter can take the beat |
| AXI4-Lite | AW, W or AR valid without READY. B missing after AW and W, or R missing after AR, while the adapter can take the beat |
| TL-UL with one context | A valid without A ready, or no D valid after the A handshake |
| TL-UH and TL-UL with several contexts | A beat offered without A ready, or D still due after the last A beat while its context can accept D |

APB SETUP, AHB BUSY with no transfer to advance, waits for more write data
and waits for network response space do not count.

On [pipelined Wishbone](wishbone-pipelined.md#target-timeout) with several
requests,
acceptance, termination or a buffered response restarts the shared count.

AXI counts AW, W, AR, B and R separately. Any channel that reaches the
limit sets the target status. When the adapter holds off an eligible B or R,
all five counts restart. A row table requires an outstanding response in that
direction. Its pooled ID check also requires an owner for the offered ID.
Network definitions reject pooled IDs with timeouts.

Each response channel still shares its count across IDs, so
continued responses on that channel can hide an unanswered request.

TL-UH and multi-context TL-UL use one watchdog per packet context. Each A or D
handshake restarts that context's count. The
[TL-UH watchdog](tilelink-uh-targets.md#watchdog) covers shared D channel waits
and responses after expiry. All TileLink targets reject `on_expiry: error`.

Expiry raises `nl_t_<target>_timed_out` until common reset. Under
`on_expiry: report`, TL-UH and multi-context TL-UL targets can continue to
complete work after expiry. The other adapters, including single-context TL-UL,
use these response rules.

| Setting | Responses after expiry |
| --- | --- |
| `on_expiry: report` | Unanswered and later work receives no response |
| `on_expiry: error` | Mapped work returns errors with zero read data, except for a failed exclusive write as described below |

Responses already held by the target adapter can still leave. Completed target
accesses are not rolled back. Late responses are discarded.

APB and Lite issue the remaining physical words of a started read.
Full AXI drains issued reads. An untagged classic Wishbone target waits for
termination and continues the remaining words of a started read.
Unfinished writes receive no further data, except one End-of-Burst transfer
on a tagged Wishbone target.

A pipelined Wishbone target issues no further STB and holds an already offered
request stable until acceptance. A tagged Wishbone target only ends its
[burst](wishbone-registered-feedback.md#target-timeout) with at most one more
transfer.

Unfinished AHB write blocks stay BUSY. Issued AHB reads finish and leave IDLE.
Only common reset clears the failed state.

## Timeout edge cases

The cycle in which a wait reaches `cycles` sets the status. A handshake
that ends the wait on that cycle prevents expiry from that wait.
After expiry, system logic must observe the status output when `on_expiry` is
`report`.

With `on_expiry: error`, a mapped exclusive write that arrives after timeout
does not reach the target. It returns OKAY if the network monitor has no
matching reservation or the reader table has no matching entry. Otherwise it
returns SLVERR. See [Exclusive writes after timeout](exclusive-access.md#exclusive-writes-after-timeout).

With this setting, failed reads continue from their current beat with zero
data. Writes return one B after consuming remaining W. AXI initiators
with `slverr_only: false` return DECERR for window decode misses.
AXI writes retain each initiator's order,
AXI reads complete in queue order, and Lite completes packets in order. Issued
bus valid and payload stay stable until the late target handshake, then its
response is discarded.

An already driven AHB address phase can complete once when HREADY returns. No
other write transfer starts. A failed default target applies its timeout
behavior to later misses sent to it.
