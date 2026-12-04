"""Build a read-order search with no ID payload in its cross-component monitor."""
from netlist_aig import Circuit, Fifo


class ReadCircuit(Circuit):
    def __init__(self, path, manifest):
        self.ports_by_name = {p["name"]: p["value"] for p in manifest["ports"]}
        self.reset = self.ports_by_name["reset_n"]
        super().__init__(path)
        self.ghosts = []
        self.update = {}
        self.manifest = manifest

    def compute(self, i, width, op, args):
        # The search starts just after reset. Lean checks the reset edge itself.
        if i == self.reset:
            return [1]
        return super().compute(i, width, op, args)

    def on(self, i):
        return self.bits[i][0]

    def ghost(self, count):
        bits = [self.aig.latch() for _ in range(count)]
        self.ghosts.extend(bits)
        return bits


def face(c, sources, *, named=False):
    values = c.ports_by_name
    port = {name: f'(vi design "{name}")' for name in values} if named else values
    i, t = "nl_i_s0_", "nl_t_t0_"
    ids = c.values[values[i + "arid"]][0]
    pipe = {"rst": port["reset_n"], "inValid": port[i+"arvalid"], "inReady": port[i+"arready"],
            "outValid": port[i+"rvalid"], "outReady": port[i+"rready"],
            "popAlso": [port[i+"rlast"]], "inputs": [port[i+"arid"]], "outputs": [port[i+"rid"]],
            "depth": 3, "through": False, "widths": [ids]}
    base = 3 + 3 * ids
    reads = {"rst": port["reset_n"], "arValid": port[t+"arvalid"], "arReady": port[t+"arready"],
             "arLen": port[t+"arlen"], "rValid": port[t+"rvalid"], "rReady": port[t+"rready"],
             "rLast": port[t+"rlast"], "lenWidth": c.values[values[t+"arlen"]][0], "depth": 1,
             "base": base}
    channels = [f"nl_i_s{k}_{ch}" for k in range(sources) for ch in ("ar", "aw")]
    return {"pipe": pipe, "target": reads, "awValid": port[t+"awvalid"], "awReady": port[t+"awready"],
            "bValid": port[t+"bvalid"], "bReady": port[t+"bready"],
            "flag": base + 1 + 2 * reads["lenWidth"],
            "singleValid": [port[ch+"valid"] for ch in channels],
            "singleLen": [port[ch+"len"] for ch in channels]}


def id_storage(c, pipe):
    """Recover the local ID muxes, including the AR skid, from this lowering."""
    m = c.manifest
    desc, staged = (m["signals"]["source/s0/rr." + key] for key in ("desc.id", "rsp_id"))
    registers = [desc, staged]
    next_value = {out: data for out, data, *_ in c.states}
    def origin(value):
        return m["parts"][m["origins"][value]]["step"]
    engine = "source/s0:component/source/s0"
    if any(origin(v) != engine or v not in next_value for v in registers):
        raise ValueError("missing source ID registers")

    def path(v):
        if v == pipe["inputs"][0]:
            return "address"
        if v in registers:
            return ("saved", registers.index(v))
        _, op, args = c.values[v]
        if op == "state" and origin(v) == "source/s0:pipe/source/s0/pipe/ar":
            registers.append(v)
            return ("saved", len(registers) - 1)
        if op == "bit_or" and c.values[args[1]][1:] == ("constant", [0]):
            return path(args[0])
        if op == "select" and origin(v).startswith("source/s0:"):
            sel, yes, no = args
            return ("mux", sel, path(yes), path(no))
        raise ValueError(f"unsupported source ID driver {v}: {op}")
    output = path(pipe["outputs"][0])
    writes = [path(next_value[v]) for v in registers]  # includes the skid found at the descriptor
    if len(registers) != 3 or len(set(registers)) != 3:
        raise ValueError("expected a descriptor, staged response and AR skid")
    return registers, writes, output


def endpoints(c, f, capture_ids):
    a, p, read = c.aig, f["pipe"], f["target"]
    push = a.AND(c.on(p["inValid"]), c.on(p["inReady"]))
    pop = a.all(c.on(v) for v in [p["outValid"], p["outReady"], *p["popAlso"]])
    # Reserve the same ghost indexes as the real ID queue in Lean. The order
    # search does not read or update its data bits.
    q = Fifo(a, c.ghost, p["depth"], p["widths"])
    bypass = a.all([push, pop, q.valid[0] ^ 1])
    store, load = a.AND(push, bypass ^ 1), a.AND(pop, bypass ^ 1)
    data = c.bits[p["inputs"][0]] if capture_ids else [0] * p["widths"][0]
    q.wire(c.update, store, [data], load)
    if not capture_ids:
        for entry in q.entries:
            for bit in entry[0]:
                c.update[bit] = 0

    tgt_ar = a.AND(c.on(read["arValid"]), c.on(read["arReady"]))
    beat = a.AND(c.on(read["rValid"]), c.on(read["rReady"]))
    last = c.on(read["rLast"])
    tgt = Fifo(a, c.ghost, 1, [read["lenWidth"]])
    tgt.wire(c.update, tgt_ar, [c.bits[read["arLen"]]], a.AND(beat, last))
    count, carry = c.ghost(read["lenWidth"]), 1
    for bit in count:
        c.update[bit] = a.MUX(beat, a.MUX(last, 0, a.XOR(bit, carry)), bit)
        carry = a.AND(bit, carry)
    read_ok = a.OR(beat ^ 1, a.AND(tgt.valid[0], a.XOR(last, a.eq(count, tgt.head(0))) ^ 1))
    aw = a.AND(c.on(f["awValid"]), c.on(f["awReady"]))
    b = a.AND(c.on(f["bValid"]), c.on(f["bReady"]))
    flag, = c.ghost(1)
    c.update[flag] = a.MUX(aw, 1, a.MUX(b, 0, flag))
    single = [a.OR(c.on(v) ^ 1, c.is_k(c.bits[length], 0))
              for v, length in zip(f["singleValid"], f["singleLen"])]
    return q, store, load, bypass, a.all([read_ok, a.OR(c.on(f["bValid"]) ^ 1, flag), *single])


def search_model(c, f, storage, file, fault=None):
    q, push, pop, bypass, env = endpoints(c, f, capture_ids=(fault == "wrong_rid"))
    a = c.aig
    regs, writes, output = storage
    base = len(c.ghosts)
    marks = [c.ghost(len(regs)) for _ in q.valid]

    def tracks(row, path):
        if path == "address":
            return int(row is None)
        if path[0] == "saved":
            return 0 if row is None else marks[row][path[1]]
        _, condition, yes, no = path
        return a.MUX(c.on(condition), tracks(row, yes), tracks(row, no))
    for i, valid in enumerate(q.valid):
        above = q.valid[i+1] if i+1 < q.depth else 0
        below = q.valid[i-1] if i else 1
        for col, path in enumerate(writes):
            cur, fresh = tracks(i, path), tracks(None, path)
            up = tracks(i+1, path) if i+1 < q.depth else 0
            c.update[marks[i][col]] = a.MUX(pop,
                a.MUX(push, a.MUX(above, up, a.MUX(valid, fresh, cur)), a.MUX(above, up, cur)),
                a.MUX(push, a.MUX(valid, cur, a.MUX(below, fresh, cur)), cur))
    goal = a.all([q.ok(push, pop), bypass ^ 1, a.OR(pop ^ 1, tracks(0, output))])
    bad = goal ^ 1
    # Ask for the particular observable failure, in addition to a failure of order.
    if fault == "wrong_rid":
        rid = c.bits[f["pipe"]["outputs"][0]]
        bad = a.all([bad, pop, q.valid[0], a.eq(rid, q.head(0)) ^ 1])
    elif fault == "duplicate_response":
        ar, second, responded = c.ghost(3)
        c.update[ar] = a.OR(ar, push)
        c.update[second] = a.OR(second, a.AND(ar, push))
        c.update[responded] = a.OR(responded, pop)
        bad = a.all([bad, ar, second ^ 1, push ^ 1, responded, pop])
    broken, = c.ghost(1)
    c.update[broken] = a.OR(broken, env ^ 1)
    for latch in a.latches:
        if latch[0] in c.update:
            latch[1] = c.update[latch[0]]
    a.write(file, a.all([broken ^ 1, env, bad]))
    return base, len(c.ghosts) - 1
