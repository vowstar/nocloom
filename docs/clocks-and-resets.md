# Clocks and resets

## Domains

| Field | Meaning | Default or range |
| --- | --- | --- |
| `name` | Domain identifier | Required |
| `clock_port` | Input clock name. Use the physical root's port when given. | Required |
| `reset_port` | Declared active-low reset | Required |
| `reset_synchronizer` | Release reset through two registers on the domain's input clock | `true` |
| `test_port` | Declared gate test input | Required when the domain is gated |
| `period_ps` | Exact period or minimum edge spacing in whole picoseconds | Optional unquoted decimal integer. 100 to 576460752303423487 |
| `gated` | Enable domain gating | `true` |
| `ratio` | Use one of every `ratio` rising edges of the parent or input clock | Optional. At least 1 |
| `enable_port` | Use the rising edges marked by this input. Omit it and `ratio` to use every input edge | Optional. Not with `ratio` |
| `clock_root` | Explicit physical root. Equal periods do not establish a common root | Required when roots are declared |
| `edge_parent` | Parent domain in the same root. Parent relations must be acyclic. | Required with `ratio` or `enable_port` when roots are declared |
| `ungate_port` | Hold this domain's clock gates open | Optional |
| `parity_error_port` | Output that reports a link parity error in this domain | Required with [link parity](link-parity.md) on a domain with an endpoint or switch, otherwise rejected |

The 32-bit counter holds 0 to `ratio - 1`. The ratio product must fit in 64 bits.

A root has `name`, `clock_port` and optional `period_ps` (100 to 1000000000).
If omitted, declarations on fixed chains supply the root period and must agree.
A value below 100, such as a period given in nanoseconds, is rejected. The
upper bound is also the largest time in [path reports](path-report.md) and
[timing results](timing-results.md).

| Where | Period rule |
| --- | --- |
| Fixed ratios only, with a known root period | Multiply the root period by the chain ratio. A declaration must equal this value. |
| Fixed ratios only, without an explicit root | Use the domain's own declaration if present. |
| Includes an enable port | A declaration promises a minimum spacing between successive edges. |
| Minimum for a promise | Take the largest of the known derived period and each ancestor's promise times the ratios below it. Use this minimum if the declaration is omitted. |
| Only a promise is known | Use the promise for planning. The physical root period stays unknown. |
| No period can be derived and none is declared | The domain period is unknown. |
| Maximum domain declaration | Divide the largest unsigned 64-bit integer by the maximum word ratio of 32 (128 bytes over 4 bytes). A derived period can reach this limit times the chain ratio. |

Crossing depths and link word widths use nominal periods and spacing promises.
Timing bounds use the shortest possible physical periods across clock modes.
See [clock domains](../examples/apb_domains.yaml), [clocked graphs](../examples/axi4_graph_clocked.yaml)
and the mixed protocol [SoC example](../examples/soc_mixed.yaml).

## Reset release

Each reset declaration has `name`. A domain uses two registers on its input
clock to release reset by default. Set `reset_synchronizer: false` for a
direct connection. The system must meet recovery and removal times against
the clock of each directly reset register.

Domains can share a reset port and choose synchronization separately.
If unrelated clocks share a direct reset port, the system must release reset
at a time that is safe for all of them.

AHB initiator address phase registers use their domain's `reset_port` directly.
With the reset synchronizer, deassert this port synchronously after a rising
HCLK edge. A direct connection follows the timing conditions above. HREADYOUT
is high during reset. The first address phase after the reset port deasserts
can be accepted. With the synchronizer, the data phase waits for domain reset
release.

`reset_coverage: all` resets payload and control registers. With `minimal`,
pipe and clock crossing payload registers retain their contents and occupancy
clears. After a common reset, a stored payload becomes valid after a new write.
Use `minimal` to reduce area or `all` to clear unused payload. Both modes clear
reset-handshake counters synchronously while handshake enable is low.

`output.register_reset: asynchronous` clears registers when reset goes low.
With `synchronous`, registers clear on rising edges while reset is low.
Every clock must run during synchronous reset. Clock gates pass their clocks
while their domains are in reset.

Common reset asserts every reset port together and cancels in-flight
transactions. With synchronous registers, keep every port low until each domain
has sampled its port low on two rising edges of its own clock.

Reset one domain alone only without boundary-crossing traffic. For
each crossing with a reset handshake, hold a one-sided reset port low for at
least `n + 2` cycles of the opposite clock. Use the synchronizer stage count
for `n`. The start of the count depends on the register reset style.

| `output.register_reset` | Start of the count |
| --- | --- |
| `asynchronous` | The falling edge of the reset port |
| `synchronous` | The second rising edge of the domain's own clock that samples the port low |

An opposite-clock edge at the same moment as the start counts. Count only
clock edges that reach the crossing. New traffic can start as soon as the port
is high. The crossing accepts it after both sides have opened.

With a reset handshake, each side waits for `n` local edges and a low
acknowledgment before raising its announcement. The other side samples the
announcement through `n` stages. Its last sample returns through another
`n` stages as the acknowledgment. A side needs both its own acknowledged
announcement and a high sample of the other announcement to pass words.

While a side is closed, each of its rising edges clears its count and slot
index. A stopped clock postpones these steps.

Without a reset handshake, both sides must assert reset together. They can
release separately.

If a reset cuts a packet, reset every domain that packet touched together before
further use. Queued words of a cut packet can start an access or join a later
packet. A cut packet can hold its occupied output, link or target until that
common reset. Paths sharing none of those resources continue.

A complete target request can finish after its initiator resets. The initiator
drops a response with no waiting transaction.

## Clock gates

Top-level `clock_gating: false` disables automatic gates. With the default
`true`, each switch in a gated domain has one gate. A domain with
`gated: false` uses its domain clock for all switches and endpoints.

An endpoint's optional `clock_gating` object applies to all its route classes
or target flows.

| Field | Meaning | Default |
| --- | --- | --- |
| `protocol` | Gate the protocol zone | `true` |
| `transport` | Gate the transport zone | `true` |
| `single_gate` | Share one gate between both zones | `false` |

| `protocol` | `transport` | `single_gate` | Gates |
| --- | --- | --- | --- |
| `true` | `true` | `false` | One per zone |
| `true` | `true` | `true` | One for both zones |
| `false` | `true` | `false` | Transport only |
| `true` | `false` | `false` | Protocol only |
| `false` | `false` | `false` | None |

A zone without a gate uses the domain clock. A zone with no registers needs no
gate. The map reports the generated gate count. An explicit endpoint setting
requires top-level `clock_gating: true` and a domain with `gated: true`.
Invalid combinations produce `NCL_ENDPOINT_CLOCK_GATING`.

Synchronizers for crossings, reset handshakes, explicitly ungated pipes and
the exclusive monitor's free-running state use the domain clock.

A clock gate opens for incoming work and closes only while all its zones are
idle. A two-bit remaining-edge count keeps it open for three edges after reset
and two edges after sampled activity. Two bits encode values 0 to 3: three edges
drain reset-synchronized handshakes and two edges cover a registered wake plus
retirement before gating off.

Idle edges without a wake decrement the count to zero. Incoming work requests
the next complete domain-clock pulse. The gated output passes a full pulse
without a rising edge inside a high phase. The map records this count in
`network.clock_gates[].remaining`.

Source protocol logic wakes for bus requests and returned responses. Target
protocol logic wakes for network requests and target bus responses. An offered
response keeps its receiving region active while the consumer applies
backpressure.

After a target timeout, the target protocol zone keeps its clock gate open
until common reset. The status port `nl_t_<target>_timed_out` stays high for
the same time. TL-UH and multi-context TL-UL targets are exceptions. Their
status stays high, but their gates can close when no work is pending. See
[TileLink progress](tilelink.md#errors-and-progress).

A high test or ungate input opens its gates. The test input goes to the test
pin of each gate cell, or to its enable when a bound cell has no test pin. The
ungate input joins the enable of each gate, so it can hold the clocks on in
functional mode while the test input stays low.

## Crossings and timing constraints

See [clock crossings](clock-crossings.md) for asynchronous FIFO, related-clock
and edge-aligned crossing options, depth formulas and validation rules. Use
`--cdc-constraints` to generate the
[SDC and preserve list](timing-constraints.md#cdc-constraints).

## Reset timing

With synchronous reset, hold each reset port low for at least two rising edges
of every domain clock it resets. For a domain with `ratio`, count
divided-clock edges. With `enable_port`, count the edges the input selects.
One-sided resets also follow the duration in [reset release](#reset-release).
A stopped clock leaves registers unchanged, including unknown power-up values.

For an asynchronous FIFO, stop new traffic, drain all transactions and
isolate the interfaces. Keep both clocks running. Without a reset handshake,
assert reset on both sides together. Check each direction in
`network.cdc.cuts` in the map. For each Gray count and handshake signal,
the old value must leave the sending register and reach the first receiving
stage before it can sample after release. Include reset distribution,
clear-to-output delay, data delay, clock skew, setup time and uncertainty.
Check the minimum pulse width at every asynchronous clear pin. With a
synchronous clear, allow for any release chain before counting the two
effective edges.

Before a one-sided reset with a handshake, drain traffic in both directions.
For each affected FIFO, including the return path, hold reset low for at
least `n + 2` effective peer cycles, where `n` is the FIFO's
`synchronizer_stages` value. With synchronous registers,
the default reset synchronizer clears on the first local rising edge and the
FIFO clears on the second. Count from the second effective local rising edge
that samples the port low. Counting from the port transition can lose the
first words after reset without an error. If one port resets several FIFOs,
use the latest required release time.

Verify that the resetting side stops before its peer clears the count.
Both sides need a clock edge that writes zero while the FIFO is
disabled. Verify this before release. Wait for the handshake to finish before
resetting either side again. A longer pulse cannot correct a late stop. If you
cannot verify the sequence, reset both sides together.

With the reset synchronizer, reset enters on the first input-clock edge and
clears domain registers on the next domain edge in synchronous mode. AHB
address phase registers use the direct reset timing in [reset release](#reset-release).
A directly driven reset clears on the first domain edge. Outputs can change
before those edges, even while the reset port is low.

With the reset synchronizer, a domain releases on its second input-clock rising
edge after the reset port rises. Endpoint ready and valid stay low until release.
AHB HREADYOUT is the exception. An AHB initiator drives it high while its reset
port is low. Its HRESP stays low until release.

For a domain with `ratio` or `enable_port`, reset resynchronization uses the
input clock. The domain logic uses the selected clock.

Traffic waits in or before the crossing until domain reset releases. An AHB
initiator can capture its first address phase during [reset release](#reset-release).
With `reset_coverage: all`, a selected word can acquire cleared payload during
the one-sided-reset synchronization window. With `minimal`, pipe and crossing
payloads retain their values while occupancy clears.

Related crossings reset their local and returned counts in both coverage modes
to prevent stale-word replay.

## Clock and binding validation

Clock and reset ports must be distinct legal Verilog identifiers without the
`nl_` or `nocloom_` prefix. Verilog-2001 keywords are rejected.
Unknown domain ports give `NCL_DOMAIN_REFERENCE`. Resets must serve a domain.

Domains can share reset, test, enable and ungate ports. Every enable port must
serve a domain. Unused test or ungate ports remain inputs without loads.

See [Technology cells](technology-cells.md) for binding rules and wrapper ports.

Every divided or qualified domain takes the root clock through one gate. A
divider's counter advances on its parent's selected edges. Test and ungate
inputs pass all parent edges, or all input edges for a domain without a parent.

Node clock bindings select a clocked graph. Each node then needs a domain, and
each declared domain must be used.

Without node bindings, the network requires one domain. Stopped clocks stall
their routes until participating clocks and consumers resume.
