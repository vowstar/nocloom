#!/usr/bin/env python3
"""Models of a netlist for the invariant search of tests/run_rtl_proof.py.

Usage: netlist_aig.py NETLIST REFINEMENT.json SOURCE_PREFIX OUT.aig
          [--spec TARGET_PREFIX K BOUND ACCEPT WINDOW SIZE DEPTH SAFETY.json]
       netlist_aig.py NETLIST --clauses PLA OUT.json [--ghosts G]

Writes a binary AIGER model of the netlist after reset: every register starts
at its reset value, and the single output is true when an edge with reset high
and the single-beat source assumption breaks the transaction guard of
NetlistCheck.TransactionRefinement. `pdr -d` in ABC then proves the output
unreachable and writes the inductive invariant as a PLA. `--clauses PLA OUT`
turns that PLA into register clauses (value index, bit, polarity) as JSON.

With `--spec`, the model adds the observer of
NetlistCheck.Symbolic.pairObserver (ghost bits after the registers, in the same
order), assumes the safety clauses, the source, endpoint and answer
assumptions of `pairEnv`, and its output is an edge that breaks `pairGoal`.
It prints the number of ghost bits.

Nothing here is trusted. Lean checks the clauses and every obligation that
uses them (NetlistCheck/SymbolicRun.lean, NetlistCheck/SymbolicPairs.lean).
"""
import argparse
import json
import re
import sys
from pathlib import Path


class Aig:
    def __init__(self):
        self.count = 0
        self.inputs, self.latches, self.ands = [], [], []
        self.cache = {}

    def var(self):
        self.count += 1
        return 2 * self.count

    def input(self):
        lit = self.var()
        self.inputs.append(lit)
        return lit

    def latch(self):
        lit = self.var()
        self.latches.append([lit, None])
        return lit

    def AND(self, a, b):
        if a == 0 or b == 0 or a == (b ^ 1):
            return 0
        if a == 1:
            return b
        if b == 1 or a == b:
            return a
        key = (max(a, b), min(a, b))
        if key not in self.cache:
            lit = self.var()
            self.ands.append((lit,) + key)
            self.cache[key] = lit
        return self.cache[key]

    def OR(self, a, b):
        return self.AND(a ^ 1, b ^ 1) ^ 1

    def XOR(self, a, b):
        return self.OR(self.AND(a, b ^ 1), self.AND(a ^ 1, b))

    def MUX(self, c, a, b):
        return self.OR(self.AND(c, a), self.AND(c ^ 1, b))

    def all(self, lits):
        r = 1
        for x in lits:
            r = self.AND(r, x)
        return r

    def any(self, lits):
        r = 0
        for x in lits:
            r = self.OR(r, x)
        return r

    def eq(self, xs, ys):
        return self.all(self.XOR(a, b) ^ 1 for a, b in zip(xs, ys))

    def ult(self, xs, ys):
        lt = 0
        for a, b in zip(xs, ys):
            lt = self.OR(self.AND(a ^ 1, b), self.AND(self.XOR(a, b) ^ 1, lt))
        return lt

    def sub(self, xs, ys):
        out, carry = [], 1
        for a, b in zip(xs, ys):
            b ^= 1
            out.append(self.XOR(self.XOR(a, b), carry))
            carry = self.OR(self.AND(a, b), self.AND(carry, self.XOR(a, b)))
        return out

    def write(self, path, bad):
        """Binary AIGER: inputs, latches, then gates in creation order."""
        ni, nl = len(self.inputs), len(self.latches)
        ren = {lit: 2 * (k + 1) for k, lit in enumerate(self.inputs)}
        ren.update({lit: 2 * (ni + k + 1) for k, (lit, _) in enumerate(self.latches)})
        ren.update({lit: 2 * (ni + nl + k + 1) for k, (lit, _, _) in enumerate(self.ands)})

        def r(x):
            return x if x < 2 else ren[x & ~1] | (x & 1)
        out = bytearray(f"aig {ni + nl + len(self.ands)} {ni} {nl} 1 {len(self.ands)}\n".encode())
        for _, nxt in self.latches:
            out += f"{r(nxt)}\n".encode()
        out += f"{r(bad)}\n".encode()
        for lit, a, b in self.ands:
            lit, a, b = r(lit), r(a), r(b)
            a, b = max(a, b), min(a, b)
            for delta in (lit - a, a - b):
                while delta & ~0x7F:
                    out.append((delta & 0x7F) | 0x80)
                    delta >>= 7
                out.append(delta)
        with open(path, "wb") as f:
            f.write(out)


def bits_of(value, width):
    return [(value >> b) & 1 for b in range(width)]


class Circuit:
    """The netlist bit by bit. A register bit is stored as its value XOR its
    reset bit, so the AIGER initial state (all zero) is the reset state."""

    def __init__(self, path):
        self.aig = Aig()
        self.ports, self.values, self.states, self.drivers = [], [], [], []
        for line in open(path):
            p = line.split()
            if not p or p[0].startswith("#"):
                continue
            if p[0] == "port":
                self.ports.append((p[1] == "input", int(p[2]), p[3]))
            elif p[0] == "value":
                self.values.append((int(p[1]), p[2], [int(x) for x in p[3:]]))
            elif p[0] == "state":
                if len(p) != 6:
                    raise ValueError("a register without reset")
                self.states.append([int(x) for x in p[1:]])
            elif p[0] == "driver":
                self.drivers.append((int(p[1]), int(p[2])))
            elif p[0] == "synchronizer":
                raise ValueError("synchronizer stages are outside this search")
        a = self.aig
        self.port_bits = {p: [a.input() for _ in range(w)]
                          for p, (inp, w, _) in enumerate(self.ports) if inp}
        self.init = {s[0]: s[4] for s in self.states}
        self.latch_of = {}
        self.latch_bits = []
        for s in self.states:
            width = self.values[s[0]][0]
            self.latch_of[s[0]] = [a.latch() for _ in range(width)]
            self.latch_bits += [(s[0], b, (s[4] >> b) & 1) for b in range(width)]
        self.bits = []
        for i, (w, op, args) in enumerate(self.values):
            self.bits.append(self.compute(i, w, op, args))
        self.after = {}
        index = {lit: row for row in a.latches for lit in [row[0]]}
        for out, nxt, _, rst, init in self.states:
            low = self.bits[rst][0] ^ 1
            reset_bits = bits_of(init, self.values[out][0])
            vals = [a.MUX(low, c, d) for c, d in zip(reset_bits, self.bits[nxt])]
            self.after[out] = vals
            for b, (lit, v) in enumerate(zip(self.latch_of[out], vals)):
                index[lit][1] = v ^ ((init >> b) & 1)

    def compute(self, i, w, op, args):
        a, B = self.aig, self.bits
        if op == "input":
            return self.port_bits[args[0]]
        if op == "constant":
            return bits_of(args[0], w)
        if op == "state":
            return [lit ^ ((self.init[i] >> b) & 1) for b, lit in enumerate(self.latch_of[i])]
        if op == "zero_extend":
            return B[args[0]] + [0] * (w - len(B[args[0]]))
        if op == "unsigned_less":
            return [a.ult(B[args[0]], B[args[1]])]
        if op == "equal":
            return [a.eq(B[args[0]], B[args[1]])]
        if op == "bit_not":
            return [x ^ 1 for x in B[args[0]]]
        if op in ("bit_and", "bit_or", "bit_xor"):
            f = {"bit_and": a.AND, "bit_or": a.OR, "bit_xor": a.XOR}[op]
            return [f(x, y) for x, y in zip(B[args[0]], B[args[1]])]
        if op == "keep":
            return list(B[args[0]])
        if op == "select":
            return [a.MUX(B[args[0]][0], x, y) for x, y in zip(B[args[1]], B[args[2]])]
        if op == "subtract":
            return a.sub(B[args[0]], B[args[1]])
        if op == "slice":
            off = self.values[args[1]][2][0]
            return B[args[0]][off:off + w]
        if op == "concat":
            return B[args[1]] + B[args[0]]
        raise ValueError(f"operation {op} is outside this search")

    def is_k(self, bits, k):
        return 0 if k >> len(bits) else self.aig.eq(bits, bits_of(k, len(bits)))

    def input_value(self, name):
        port = next(p for p, (inp, _, n) in enumerate(self.ports) if inp and n == name)
        return self.port_bits[port]


def transaction_guard(c, mapping):
    """NetlistCheck.TransactionRefinement.Map.guard on one edge."""
    a, B = c.aig, c.bits
    faces, tx = mapping["boundaries"], mapping["transactions"]
    read, write = mapping["context_count"], tx["write_count"]
    same = lambda x, y: a.XOR(x, y) ^ 1
    le_one = lambda bits: a.OR(c.is_k(bits, 0), c.is_k(bits, 1))

    def face(name, selector):
        f = faces[name]
        return f["valid"], f["ready"], f["last"], f[selector]

    req_in, req_out = face("req/entry", "write"), face("req/exit", "write")
    rsp_in, rsp_out = face("rsp/entry", "source"), face("rsp/exit", "source")
    transfer = lambda f: a.AND(c.is_k(B[f[0]], 1), c.is_k(B[f[1]], 1))
    transfer_as = lambda f, s: a.AND(transfer(f), c.is_k(B[f[3]], s))

    def patterns(before, req, rsp, after):
        return a.any([a.all([req ^ 1, rsp ^ 1, same(before, after)]),
                      a.all([before ^ 1, req, rsp ^ 1, after]),
                      a.all([before, req ^ 1, rsp, after ^ 1])])

    def counts(r, w):
        return a.all([le_one(r), le_one(w), a.OR(c.is_k(r, 0), c.is_k(w, 0))])

    def occupied(is_write, at_next):
        i = write if is_write else read
        return c.is_k(c.after[i] if at_next else B[i], 1)

    any_occ = lambda at_next: a.OR(occupied(False, at_next), occupied(True, at_next))

    def kind(is_write):
        return patterns(occupied(is_write, False), transfer_as(req_in, int(is_write)),
                        transfer_as(rsp_in, int(not is_write)), occupied(is_write, True))

    def same_transfer(x, y):
        t = transfer(x)
        sel = a.eq(B[x[3]], B[y[3]]) if len(B[x[3]]) == len(B[y[3]]) else 0
        return a.AND(same(t, transfer(y)), a.OR(t ^ 1, a.all(
            [c.is_k(B[x[2]], 1), c.is_k(B[y[2]], 1), le_one(B[x[3]]), sel])))

    def payload(t, lanes):
        return a.OR(t ^ 1, a.all(a.eq(B[p], B[q]) if len(B[p]) == len(B[q]) else 0
                                 for p, q in lanes))

    return a.all([
        counts(B[read], B[write]), counts(c.after[read], c.after[write]), kind(False), kind(True),
        patterns(any_occ(False), transfer(req_in), transfer(rsp_in), any_occ(True)),
        same_transfer(req_in, req_out), same_transfer(rsp_in, rsp_out),
        payload(transfer(req_in), tx["request_payload"]),
        payload(transfer(rsp_in), tx["response_payload"]),
    ])


def single_beat(c, src):
    """NetlistCheck.Symbolic.singleBeat."""
    a = c.aig
    rows = [("arvalid", "arlen", 0), ("awvalid", "awlen", 0), ("wvalid", "wlast", 1)]
    return a.all(a.OR(c.is_k(c.input_value(src + v), 1) ^ 1, c.is_k(c.input_value(src + f), k))
                 for v, f, k in rows)


class Fifo:
    """NetlistCheck.Symbolic.Fifo: valid bits, then entries field by field.
    A push writes behind the last valid entry, a pop shifts every entry down."""

    def __init__(self, a, new, depth, widths):
        self.a, self.depth, self.widths = a, depth, widths
        self.valid = new(depth)
        self.entries = [[new(w) for w in widths] for _ in range(depth)]

    def wire(self, update, push, values, pop):
        a, d = self.a, self.depth
        both, only_pop, only_push = a.AND(push, pop), a.AND(pop, push ^ 1), a.AND(push, pop ^ 1)
        for i in range(d):
            below = self.valid[i - 1] if i else 1
            above = self.valid[i + 1] if i + 1 < d else 0
            v = self.valid[i]
            update[v] = a.any([a.AND(both, v), a.AND(only_pop, above),
                               a.AND(only_push, a.OR(v, below)),
                               a.all([push ^ 1, pop ^ 1, v])])
            for f, w in enumerate(self.widths):
                for b in range(w):
                    cur = self.entries[i][f][b]
                    up = self.entries[i + 1][f][b] if i + 1 < d else 0
                    x = values[f][b] if b < len(values[f]) else 0
                    update[cur] = a.MUX(both, a.MUX(above, up, a.MUX(v, x, cur)),
                                        a.MUX(only_pop, a.MUX(above, up, cur),
                                              a.MUX(only_push, a.MUX(v, cur, a.MUX(below, x, cur)),
                                                    cur)))

    def head(self, f):
        return self.entries[0][f]

    def ok(self, push, pop):
        """No pop when empty, no push when full."""
        a = self.a
        return a.AND(a.AND(pop, self.valid[0] ^ 1) ^ 1, a.all([push, pop ^ 1, self.valid[-1]]) ^ 1)


ADDRESS = ["addr", "len", "size", "burst", "cache", "prot", "id"]
QUEUES = ["fwdAr", "openR", "retR", "tgtR", "fwdAw", "openW", "retB", "tgtAw", "tgtW", "data",
          "kind", "wSent"]
# Output channels of the design whose valid and payload hold while stalled.
HOLDS = [("tgt", "ar", ADDRESS + ["lock"]), ("tgt", "aw", ADDRESS + ["lock"]),
         ("tgt", "w", ["data", "strb", "last"]), ("src", "r", ["data", "resp", "id", "last"]),
         ("src", "b", ["resp", "id"])]


def spec_observer(c, rst, src, tgt, k, b, accept, size, depth):
    """NetlistCheck.Symbolic.pairObserver: ghost bits in index order, the
    assumptions and the named parts of the port specification."""
    a = c.aig
    names = {name: p for p, (_, _, name) in enumerate(c.ports)}
    drive = dict(c.drivers)
    side = {"src": src, "tgt": tgt}
    ghost, update = [], {}

    def new(n):
        lits = [a.latch() for _ in range(n)]
        ghost.extend(lits)
        return lits

    def bits(pre, name):
        p = names[side[pre] + name]
        return c.port_bits[p] if c.ports[p][0] else c.bits[drive[p]]

    hi = lambda pre, name: c.is_k(bits(pre, name), 1)
    fire = lambda pre, ch: a.all([rst, hi(pre, ch + "valid"), hi(pre, ch + "ready")])
    stall = lambda pre, ch: a.AND(hi(pre, ch + "valid"), hi(pre, ch + "ready") ^ 1)
    window = c.window_bits

    def miss(ch):
        return a.any(bits("src", ch + "addr")[window:])

    def same(xs, ys):
        n = max(len(xs), len(ys))
        return a.eq(xs + [0] * (n - len(xs)), ys + [0] * (n - len(ys)))
    w = lambda pre, name: len(bits(pre, name))
    fields = lambda pre, ch, fs: [w(pre, ch + f) for f in fs]
    widths = {
        "fwdAr": fields("src", "ar", ADDRESS), "openR": [w("src", "arid"), 1],
        "retR": [w("tgt", "rdata"), w("tgt", "rresp")], "tgtR": [w("tgt", "arid")],
        "fwdAw": fields("src", "aw", ADDRESS), "openW": [w("src", "awid"), 1],
        "retB": [w("tgt", "bresp")], "tgtAw": [w("tgt", "awid")], "tgtW": [],
        "data": [w("src", "wdata"), w("src", "wstrb"), w("src", "wlast")], "kind": [1],
        "wSent": []}
    q = {name: Fifo(a, new, depth, widths[name]) for name in QUEUES}
    src_fields = lambda ch: [bits("src", ch + f) for f in ADDRESS]
    read_miss = q["openR"].head(1)[0]
    write_miss = q["openW"].head(1)[0]
    data, kind = q["data"], q["kind"]
    drop = a.all([data.valid[0], kind.valid[0], kind.head(0)[0], fire("tgt", "w") ^ 1])
    take_w = a.OR(fire("tgt", "w"), drop)
    pushes = {
        "fwdAr": (a.AND(fire("src", "ar"), miss("ar") ^ 1), src_fields("ar"), fire("tgt", "ar")),
        "openR": (fire("src", "ar"), [bits("src", "arid"), [miss("ar")]], fire("src", "r")),
        "retR": (fire("tgt", "r"), [bits("tgt", "rdata"), bits("tgt", "rresp")],
                 a.AND(fire("src", "r"), read_miss ^ 1)),
        "tgtR": (fire("tgt", "ar"), [bits("tgt", "arid")], fire("tgt", "r")),
        "fwdAw": (a.AND(fire("src", "aw"), miss("aw") ^ 1), src_fields("aw"), fire("tgt", "aw")),
        "openW": (fire("src", "aw"), [bits("src", "awid"), [miss("aw")]], fire("src", "b")),
        "retB": (fire("tgt", "b"), [bits("tgt", "bresp")], a.AND(fire("src", "b"), write_miss ^ 1)),
        "tgtAw": (fire("tgt", "aw"), [bits("tgt", "awid")], fire("tgt", "b")),
        "tgtW": (fire("tgt", "w"), [], fire("tgt", "b")),
        "data": (fire("src", "w"), [bits("src", f) for f in ("wdata", "wstrb", "wlast")], take_w),
        "kind": (fire("src", "aw"), [[miss("aw")]], take_w),
        "wSent": (fire("src", "w"), [], fire("src", "b")),
    }
    for name in QUEUES:
        push, values, pop = pushes[name]
        q[name].wire(update, push, values, pop)
    goal = []
    # One edge of history per output channel: stalled, and the payload, with reset high.
    for pre, ch, fs in HOLDS:
        held = new(1)[0]
        update[held] = a.AND(rst, stall(pre, ch))
        prev = []
        for f in fs:
            cur = bits(pre, ch + f)
            lits = new(len(cur))
            for g, x in zip(lits, cur):
                update[g] = a.AND(rst, x)
            prev.append(a.OR(held ^ 1, same(cur, lits)))
        goal.append((f"hold_{pre}_{ch}", a.OR(held ^ 1, a.all([hi(pre, ch + "valid")] + prev))))

    def chain(cond, n):
        lits = new(n)
        for j, g in enumerate(lits):
            update[g] = a.all([rst, cond, lits[j - 1] if j else 1])
        return lits
    blames = [stall("tgt", "ar"), stall("tgt", "aw"), stall("tgt", "w"),
              a.AND(q["tgtR"].valid[0], hi("tgt", "rvalid") ^ 1),
              a.all([q["tgtAw"].valid[0], q["tgtW"].valid[0], hi("tgt", "bvalid") ^ 1]),
              stall("src", "r"), stall("src", "b"),
              a.all([kind.valid[0], data.valid[0] ^ 1, hi("src", "wvalid") ^ 1]),
              a.all([data.valid[0], kind.valid[0] ^ 1, hi("src", "awvalid") ^ 1])]
    env = 1
    for blame in blames:
        env = a.AND(env, a.AND(blame, chain(blame, k)[-1]) ^ 1)
    for ch in ("ar", "aw", "w"):
        wait = stall("src", ch)
        goal.append((f"accept_{ch}", a.AND(wait, chain(wait, accept)[-1]) ^ 1))
    for name in ("fwdAr", "openR", "fwdAw", "openW", "data"):
        head = a.AND(q[name].valid[0], pushes[name][2] ^ 1)
        goal.append((f"open_{name}", a.AND(head, chain(head, b)[-1]) ^ 1))
    for ch in ("ar", "aw"):
        env = a.AND(env, a.OR(hi("src", ch + "valid") ^ 1, a.all(
            [x ^ 1 for x in bits("src", ch + "addr")[:size]] +
            [c.is_k(bits("src", ch + "size"), size), c.is_k(bits("src", ch + "burst"), 1)])))
    env = a.AND(env, a.OR(hi("tgt", "rvalid") ^ 1, a.all(
        [q["tgtR"].valid[0], same(bits("tgt", "rid"), q["tgtR"].head(0)), hi("tgt", "rlast"),
         c.is_k(bits("tgt", "rresp"), 1) ^ 1])))
    env = a.AND(env, a.OR(hi("tgt", "bvalid") ^ 1, a.all(
        [q["tgtAw"].valid[0], q["tgtW"].valid[0], same(bits("tgt", "bid"), q["tgtAw"].head(0)),
         c.is_k(bits("tgt", "bresp"), 1) ^ 1])))
    for name in QUEUES:
        goal.append((f"fits_{name}", q[name].ok(*(pushes[name][i] for i in (0, 2)))))
    for ch, read in (("ar", True), ("aw", False)):
        f = q["fwdAr" if read else "fwdAw"]
        cache = f.head(ADDRESS.index("cache"))
        mapped = ([cache[0], cache[1], cache[2], a.OR(cache[3], cache[2])] if read else
                  [cache[0], cache[1], a.OR(cache[2], cache[3]), cache[3]])
        equal = [same(bits("tgt", ch + x), f.head(i)) for i, x in enumerate(ADDRESS)
                 if x != "cache"]
        goal.append((f"forward_{ch}", a.OR(fire("tgt", ch) ^ 1, a.all(
            [f.valid[0], same(bits("tgt", ch + "cache"), mapped),
             c.is_k(bits("tgt", ch + "lock"), 0)] + equal))))
    strobe, wdata = data.head(1), data.head(0)
    lanes = [a.OR(sb ^ 1, a.eq(bits("tgt", "wdata")[8 * i:8 * i + 8], wdata[8 * i:8 * i + 8]))
             for i, sb in enumerate(strobe)]
    goal.append(("forward_w", a.OR(fire("tgt", "w") ^ 1, a.all(
        [data.valid[0], kind.valid[0], kind.head(0)[0] ^ 1, same(bits("tgt", "wstrb"), strobe),
         same(bits("tgt", "wlast"), data.head(2))] + lanes))))
    resp = q["retR"].head(1)
    okay = a.all(x ^ 1 for x in resp)
    zero = lambda xs: a.all(x ^ 1 for x in xs)
    returned = a.all([q["retR"].valid[0], same(bits("src", "rresp"), resp),
                      same(bits("src", "rdata"), [a.AND(x, okay) for x in q["retR"].head(0)])])
    goal.append(("answer_r", a.OR(fire("src", "r") ^ 1, a.all(
        [q["openR"].valid[0], same(bits("src", "rid"), q["openR"].head(0)), hi("src", "rlast"),
         a.MUX(read_miss, a.AND(c.is_k(bits("src", "rresp"), 3), zero(bits("src", "rdata"))),
               returned)]))))
    goal.append(("answer_b", a.OR(fire("src", "b") ^ 1, a.all(
        [q["openW"].valid[0], q["wSent"].valid[0], same(bits("src", "bid"), q["openW"].head(0)),
         a.MUX(write_miss, c.is_k(bits("src", "bresp"), 3),
               a.AND(q["retB"].valid[0], same(bits("src", "bresp"), q["retB"].head(0))))]))))
    index = {row[0]: row for row in a.latches}
    for g in ghost:
        index[g][1] = update[g]
    return env, goal, len(ghost)


def spec_model(netlist, mapping, src, tgt, k, b, accept, window, size, depth, safety, out):
    """Write the specification model. Returns (ghost count, circuit, named goals)."""
    c = Circuit(netlist)
    c.window_bits = window
    a = c.aig
    rst = c.bits[mapping["reset"]][0]
    env, goal, count = spec_observer(c, rst, src, tgt, k, b, accept, size, depth)
    env = a.all([env, single_beat(c, src), rst])
    for clause in safety:
        env = a.AND(env, a.any(c.bits[v][bit] ^ (0 if pol else 1) for v, bit, pol in clause))
    broken = a.latch()
    a.latches[-1][1] = a.OR(broken, env ^ 1)
    a.write(out, a.all([broken ^ 1, env, rst, a.all(lit for _, lit in goal) ^ 1]))
    return count, c, goal


def explain(c, goal, cex):
    """Simulate an ABC counterexample (`write_cex -n`). Returns the parts of
    the specification that fail on its last edge, and the trace as input port
    values per edge from the reset state (for NetlistCheck.Symbolic.replay)."""
    a = c.aig
    frames = {}
    for line in Path(cex).read_text().split():
        m = re.fullmatch(r"(pi|lo)(\d+)@(\d+)=([01])", line)
        if m:
            frames.setdefault(int(m[3]), {})[(m[1], int(m[2]))] = int(m[4])
    state = {lit: 0 for lit, _ in a.latches}
    failed, inputs = [], []
    for t in range(max(frames) + 1 if frames else 0):
        val = dict(state)
        for i, lit in enumerate(a.inputs):
            val[lit] = frames.get(t, {}).get(("pi", i), 0)
        get = lambda x: x if x < 2 else val[x & ~1] ^ (x & 1)
        for lit, x, y in a.ands:
            val[lit] = get(x) & get(y)
        failed = [name for name, lit in goal if not get(lit)]
        inputs.append([[p, sum(get(x) << b for b, x in enumerate(bits))]
                       for p, bits in c.port_bits.items()])
        state = {lit: get(nxt) for lit, nxt in a.latches}
    return failed, {"inputs": inputs}


def model(netlist, mapping, src, out):
    """Write the refinement model. Returns the circuit and the named guard.
    Reset stays high from the first edge of the model, the state after the
    reset edge, as on a run that `Admitted` allows."""
    c = Circuit(netlist)
    a = c.aig
    reset = c.bits[mapping["reset"]][0]
    env = a.AND(single_beat(c, src), reset)
    guard = transaction_guard(c, mapping)
    broken = a.latch()  # the assumption failed on an earlier edge
    a.latches[-1][1] = a.OR(broken, env ^ 1)
    a.write(out, a.all([broken ^ 1, env, guard ^ 1]))
    return c, [("refinement_guard", guard)]


def clauses(netlist, pla, ghosts=0):
    """The PLA cubes are blocked states. Each becomes a clause over register
    bits ([value, bit, value of the bit]) and ghost bits (["g", index, value]).
    Cubes on the assumption latch are dropped or shortened: the invariant is
    only needed while every edge has met the assumption."""
    c = Circuit(netlist)
    broken = len(c.latch_bits) + ghosts
    names, rows = None, []
    for line in open(pla):
        line = line.strip()
        if line.startswith(".ilb"):
            names = [int(n[2:]) for n in line.split()[1:]]
        elif line and line[0] in "01-":
            rows.append(line.split()[0])
    if names is None:
        raise ValueError("no input labels in the invariant")
    out = []
    for row in rows:
        clause, keep = [], True
        for ch, latch in zip(row, names):
            if ch == "-":
                continue
            if latch == broken:
                keep = keep and ch == "0"
                continue
            if latch >= len(c.latch_bits):
                clause.append(["g", latch - len(c.latch_bits), ch == "0"])
                continue
            value, bit, init = c.latch_bits[latch]
            clause.append([value, bit, (int(ch) ^ 1 ^ init) == 1])
        if keep:
            out.append(clause)
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("netlist")
    parser.add_argument("refinement", nargs="?")
    parser.add_argument("source", nargs="?")
    parser.add_argument("out", nargs="?")
    parser.add_argument("--clauses", nargs=2, metavar=("PLA", "OUT"))
    parser.add_argument("--ghosts", type=int, default=0)
    parser.add_argument("--spec", nargs=8, metavar=("TARGET_PREFIX", "K", "B", "A", "WINDOW",
                                                    "SIZE", "DEPTH", "SAFETY.json"))
    parser.add_argument("--explain", metavar="CEX",
                        help="print the parts of the specification, or the refinement guard, "
                             "that a counterexample breaks")
    parser.add_argument("--trace", metavar="OUT.json",
                        help="with --explain: write the trace as port values per edge")
    args = parser.parse_args()
    if args.clauses:
        with open(args.clauses[1], "w") as f:
            json.dump(clauses(args.netlist, args.clauses[0], args.ghosts), f)
        return 0
    if args.spec:
        with open(args.refinement) as f:
            mapping = json.load(f)
        with open(args.spec[7]) as f:
            safety = json.load(f)
        tgt, k, b, accept, window, size, depth = args.spec[0], *map(int, args.spec[1:7])
        count, c, goal = spec_model(args.netlist, mapping, args.source, tgt, k, b, accept, window,
                                    size, depth, safety, args.out)
        if args.explain:
            failed, trace = explain(c, goal, args.explain)
            if args.trace:
                Path(args.trace).write_text(json.dumps(trace))
            print(" ".join(failed) or "none")
        else:
            print(count)
        return 0
    if not (args.refinement and args.source and args.out):
        parser.error("expected REFINEMENT.json SOURCE_PREFIX OUT.aig")
    with open(args.refinement) as f:
        mapping = json.load(f)
    c, goal = model(args.netlist, mapping, args.source, args.out)
    if args.explain:
        failed, trace = explain(c, goal, args.explain)
        if args.trace:
            Path(args.trace).write_text(json.dumps(trace))
        print(" ".join(failed) or "none")
    return 0


if __name__ == "__main__":
    sys.exit(main())
