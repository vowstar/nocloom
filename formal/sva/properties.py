"""SVA for the built-in ready/valid contracts."""
from dataclasses import dataclass, field


def concat(expressions):
    return expressions[0] if len(expressions) == 1 else "{" + ", ".join(expressions) + "}"


def any_of(expressions):
    return " || ".join(expressions) or "1'b0"


@dataclass
class Checker:
    name: str
    instance: str
    module: str
    clock: int
    reset: int
    asynchronous: bool
    ports: dict = field(default_factory=dict)
    parameters: dict = field(default_factory=dict)
    inputs: set = field(default_factory=set)
    assertions: list = field(default_factory=list)
    covers: list = field(default_factory=list)
    lines: list = field(default_factory=list)
    depth_inputs: dict = field(default_factory=dict)
    custom: bool = False
    extra_clocks: list = field(default_factory=list)
    extra_resets: list = field(default_factory=list)
    literals: dict = field(default_factory=dict)
    symbols: dict = field(default_factory=dict)

    @property
    def clocks(self):
        return [self.clock, *self.extra_clocks]

    @property
    def resets(self):
        return [self.reset, *self.extra_resets]

    @property
    def always(self):
        sensitivity = "posedge clk or negedge rst_n" if self.asynchronous else "posedge clk"
        return f"  always @({sensitivity}) begin"

    def property(self, label, kind, expression):
        self.lines.append(
            f"  {label}: {kind} property (@(posedge clk) disable iff (!rst_n) {expression});")
        if kind == "assert":
            self.assertions.append(label)
        elif kind == "cover":
            self.covers.append(label)

    def channel(self, prefix, channel, fields, input_side):
        for suffix in ("valid", "ready"):
            self.ports[prefix + suffix] = [channel[suffix]]
        if fields:
            self.ports[prefix + "data"] = fields
        self.inputs.update([channel["valid"], *fields] if input_side else [channel["ready"]])

    def hold(self, prefix, kind):
        self.property(prefix + "valid_held", kind,
                      f"{prefix}valid && !{prefix}ready |=> {prefix}valid")
        if prefix + "data" in self.ports:
            self.property(prefix + "payload_held", kind,
                          f"{prefix}valid && !{prefix}ready |=> $stable({prefix}data)")


def pipe(check, incoming, outgoing, fields, slots, bypass, enabled):
    """An independent FIFO driven solely by the transfers at the pipe boundary."""
    before, after = fields
    check.channel("in_", incoming, before, True)
    check.channel("out_", outgoing, after, False)
    if bypass is not None:
        check.ports["bypass"] = [bypass]
        check.property("static_bypass", "assume", "bypass" if enabled else "!bypass")
    check.hold("in_", "assume")
    check.depth_inputs.update(slots=slots)
    if slots == 0:
        check.property("valid_through", "assert", "out_valid == in_valid")
        check.property("ready_through", "assert", "in_ready == out_ready")
        if before:
            check.property("payload_through", "assert", "in_valid |-> out_data == in_data")
        check.property("transferred", "cover", "out_valid && out_ready")
        check.property("stalled", "cover", "out_valid && !out_ready")
        return
    check.lines += [
        "  wire push = in_valid && in_ready;",
        "  wire pop = out_valid && out_ready;",
        f"  localparam integer SLOTS = {slots};",
        "  logic [$clog2(SLOTS+2)-1:0] used;",
        "  logic filled;",
    ]
    if before:
        check.lines.append("  logic [$bits(in_data)-1:0] queue_data [0:SLOTS-1];")
    check.lines += [
        check.always,
        "    if (!rst_n) begin",
        "      used <= 0;",
        "      filled <= 0;",
        "    end else begin",
        "      if (push && !pop) used <= used + 1'b1;",
        "      if (pop && !push) used <= used - 1'b1;",
        "      if (used == SLOTS) filled <= 1;",
    ]
    if before:
        check.lines += [
            "      if (pop && used != 0) begin",
            "        for (integer i = 0; i < SLOTS-1; i = i+1)",
            "          queue_data[i] <= queue_data[i+1];",
            "      end",
            "      if (push && !(pop && used == 0)) begin",
            "        for (integer i = 0; i < SLOTS; i = i+1)",
            "          if (used == (i + (pop ? 1 : 0))) queue_data[i] <= in_data;",
            "      end",
        ]
    check.lines += ["    end", "  end"]
    check.property("capacity", "assert", "used <= SLOTS && !(used == SLOTS && push && !pop)")
    check.property("no_phantom", "assert", "out_valid |-> (used != 0 || in_valid)")
    check.property("queued_visible", "assert", "used != 0 |-> out_valid")
    check.property("empty_accepts", "assert", "used == 0 |-> in_ready")
    if before:
        check.property("ordered_payload", "assert",
                       "out_valid |-> out_data == ((used != 0) ? queue_data[0] : in_data)")
    check.property("full", "cover", "used == SLOTS")
    check.property("full_stalled_offer", "cover", "used == SLOTS && in_valid && !out_ready")
    check.property("drained", "cover", "filled && used == 0")
    check.property("stalled", "cover", "out_valid && !out_ready")


def arbiter(check, inputs, output, fields, held, markers, fair_bound, lockable, rotation):
    before, after = fields
    check.channel("out_", output, after, False)
    check.hold("out_", "assert")
    check.property("stalled", "cover", "out_valid && !out_ready")
    for i, ch in enumerate(inputs):
        check.channel(f"in{i}_", ch, before[i], True)
        check.hold(f"in{i}_", "assume")
    transfers = [f"take{i}" for i, _ in enumerate(inputs)]
    for i, take in enumerate(transfers):
        check.lines.append(f"  wire {take} = in{i}_valid && in{i}_ready;")
        if after:
            check.property(f"payload{i}", "assert", f"{take} |-> out_data == in{i}_data")
        check.property(f"served{i}", "cover", take)
    check.property("conservation", "assert", f"(out_valid && out_ready) == ({any_of(transfers)})")
    if len(inputs) == 1:
        check.property("work_conserving", "assert", "out_valid == in0_valid")
        return
    check.property("mutual_exclusion", "assert", f"$onehot0({concat(transfers)})")
    check.ports["held"] = [held]
    requests = [f"in{i}_valid" for i, _ in enumerate(inputs)]
    check.lines += [
        "  logic stall_held;",
        check.always,
        "    if (!rst_n) stall_held <= 1'b0;",
        "    else if (out_valid) stall_held <= !out_ready;",
        "  end",
    ]
    check.property("contention", "cover", f"$countones({concat(requests)}) > 1 && out_ready")
    release_terms = []
    for i, (take, (last, cut)) in enumerate(zip(transfers, markers)):
        bits = []
        for name, value in (("last", last), ("cut", cut)):
            if value is None:
                if name == "last":
                    bits.append("1'b1")
                continue
            port = f"in{i}_{name}"
            check.inputs.add(value)
            check.ports[port] = [value]
            bits.append(port)
            if value not in before[i]:
                check.property(port + "_held", "assume",
                               f"in{i}_valid && !in{i}_ready |=> $stable({port})")
        check.lines.append(f"  wire tail{i} = {any_of(bits)};")
        release_terms.append(f"({take} && tail{i})")
    check.property("grant_held", "cover", "held && out_valid && out_ready")
    packet_locks = []
    if lockable:
        check.depth_inputs.update(beats=2)
        for i, take in enumerate(transfers):
            check.lines += [
                f"  logic packet{i};",
                check.always,
                f"    if (!rst_n) packet{i} <= 1'b0;",
                f"    else if ({take}) packet{i} <= !tail{i};",
                "  end",
            ]
            check.property(f"packet_valid{i}", "assert", f"packet{i} |-> out_valid == in{i}_valid")
            check.property(f"packet_owner{i}", "assert",
                           f"packet{i} && out_valid && out_ready |-> {take}")
            packet_locks.append(f"packet{i}")
        check.property("packet_held", "cover",
                       any_of([f"(packet{i} && {take})" for i, take in enumerate(transfers)]))
    check.lines.append(f"  wire expected_held = {any_of(['stall_held', *packet_locks])};")
    check.property("held_matches_transfers", "assert", "held == expected_held")
    check.property("work_conserving", "assert",
                   f"!expected_held |-> out_valid == ({any_of(requests)})")
    if fair_bound is None:
        return
    check.depth_inputs.update(arbitration=fair_bound + 1, beats=max(2, fair_bound + 1))
    check.lines.append(f"  wire release_event = {any_of(release_terms)};")
    if rotation:
        cursor, owner, indices = rotation
        check.ports.update(cursor=[cursor], owner=[owner])
        check.lines.append(f"  localparam integer FAN_IN = {len(inputs)};")
        check.property("fair_order", "assert", "cursor < FAN_IN && (!held || owner < FAN_IN)")
    for i, take in enumerate(transfers):
        eligible = f"in{i}_valid"
        check.lines += [
            f"  logic [{(fair_bound + 1).bit_length() - 1}:0] bypassed{i};",
            check.always,
            f"    if (!rst_n) bypassed{i} <= '0;",
            f"    else if (!{eligible} || {take}) bypassed{i} <= '0;",
            f"    else if (release_event) bypassed{i} <= bypassed{i} + 1'b1;",
            "  end",
        ]
        if rotation:
            round_robin_progress(check, i, indices[i])
        else:
            check.property(f"fair{i}", "assert", f"bypassed{i} <= {fair_bound}")
        check.property(f"waited{i}", "cover", f"bypassed{i} != 0 && {take}")


def round_robin_progress(check, i, index):
    # While a request waits, its distance in the service order cannot increase.
    # Every release by another input must consume at least one position.
    rank = f"rank{i}"
    check.lines += [
        f"  wire [$bits(cursor)-1:0] start{i} = held ? owner : cursor;",
        f"  wire [31:0] {rank} = start{i} <= {index} ? {index} - start{i} :",
        f"    FAN_IN + {index} - start{i};",
    ]
    check.property(f"fair{i}", "assert",
                   f"in{i}_valid && !take{i} |=> {rank} <= $past({rank}) && "
                   f"(!$past(release_event) || {rank} < $past({rank}))")


def adapter(check, incoming, outgoing, data_in, data_out, narrow_bytes, wide_bytes, address):
    check.channel("in_", incoming, data_in, True)
    check.channel("out_", outgoing, data_out, False)
    check.hold("in_", "assume")
    check.hold("out_", "assert")
    check.property("input_transfer", "cover", "in_valid && in_ready")
    check.property("output_transfer", "cover", "out_valid && out_ready")
    check.property("stalled", "cover", "out_valid && !out_ready")
    check.depth_inputs.update(beats=wide_bytes // narrow_bytes, slots=1)
    if address is not None:
        check.ports["address"] = [address]
        # A full gather accepts each group of one aligned word in order.
        low = narrow_bytes.bit_length() - 1
        word_bit = wide_bytes.bit_length() - 1
        check.lines += [
            f"  localparam integer RATIO = {wide_bytes // narrow_bytes};",
            "  wire take = in_valid && in_ready;",
            "  wire send = out_valid && out_ready;",
            "  logic [$clog2(RATIO)-1:0] gathered;",
            f"  wire [$bits(address)-1:0] word_address = (address >> {word_bit}) << {word_bit};",
            "  logic [$bits(address)-1:0] first_word;",
            f"  wire [$clog2(RATIO)-1:0] group_index = address[{word_bit - 1}:{low}];",
            "  wire aligned = group_index == gathered && (gathered == 0 || word_address == first_word);",
            "  wire gathered_word = send && take && aligned && gathered == RATIO-1;",
            check.always,
            "    if (!rst_n) begin",
            "      gathered <= '0;",
            "      first_word <= '0;",
            "    end else if (send) begin",
            "      gathered <= '0;",
            "    end else if (take) begin",
            "      gathered <= aligned ? gathered + 1'b1 : (group_index == 0);",
            "      if (group_index == 0) first_word <= word_address;",
            "    end",
            "  end",
        ]
        check.property("full_gather", "cover", "gathered_word")


def pool(check, count, capacity, enqueues, dequeues, abstract_retire, slots, faces):
    check.ports["count"] = [count]
    check.ports["admit"] = enqueues
    check.ports["retire"] = dequeues
    check.depth_inputs.update(contexts=capacity, path_slots=slots, arbitration=faces, wait=3)
    check.lines += [
        f"  localparam integer CAPACITY = {capacity};",
        "  localparam integer COUNT_BITS = $clog2(CAPACITY+4);",
        "  logic [COUNT_BITS-1:0] used;",
        "  logic filled;",
        "  wire [COUNT_BITS-1:0] entering = COUNT_BITS'($countones(admit));",
        "  wire [COUNT_BITS-1:0] leaving = COUNT_BITS'($countones(retire));",
        check.always,
        "    if (!rst_n) begin",
        "      used <= 0;",
        "      filled <= 0;",
        "    end else begin",
        "      used <= used + entering - leaving;",
        "      if (used == CAPACITY) filled <= 1;",
        "    end",
        "  end",
    ]
    if abstract_retire:
        check.property("retirement", "assume", "leaving <= used")
    else:
        check.property("retirement", "assert", "leaving <= used + entering")
    check.property("accounting", "assert", "count == used")
    check.property("capacity", "assert", "used <= CAPACITY && used + entering <= CAPACITY + leaving")
    check.property("full", "cover", "used == CAPACITY")
    check.property("drained", "cover", "filled && used == 0")
