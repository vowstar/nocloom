#!/usr/bin/env python3
"""Read generated Verilog with slang and compare its elaborated design with the netlist.

The Lean checker (formal/lean/NetlistCheck) has its own parser for the Verilog subset
that NocLoom prints. This test gives a second, independent reading. For every design
of the netlist round trip (examples, liveness shapes and variants) it:

  1. elaborates the top module with its cell models in slang under IEEE 1364-2005
     (`--std 1364-2005`) and requires no diagnostic with every warning on, except
     nets that are driven and never read;
  2. compares slang's elaborated tree with the netlist text: ports in order with
     direction and width, every declared net and register with its kind and width,
     the driver of every net and output port, every register with its clock, reset,
     reset kind, reset value and next value, every clock gate, synchronizer chain and
     parity buffer. Elaborated types must be unsigned and equal the netlist width at
     every node of every driver;
  3. counts the syntax kinds of slang's parse tree over the corpus and requires that
     each is a construct of the Lean subset (SUBSET below names the construct of
     formal/lean/NetlistCheck/Parse.lean and the clause of IEEE 1364-2005 that gives
     its meaning).

Normalization of slang's tree before the comparison:
  - a conversion of an integer literal to a type of the same width and signedness
    is dropped: it changes the literal from a two-state to a four-state type, no bit;
  - `{K'd0, a}` is the zero extension of `a`, as the printer writes it;
  - a part-select `a[h:l]` is the slice of `a` at offset `l`, and the printer writes
    the slice of a one-bit value as the value itself.
Nothing else is rewritten: any other conversion, operator, operand order or width
is a disagreement.

slang is required: a missing tool fails. Writes only under --work, each run in a new
directory there.
"""
import argparse
import collections
import json
import re
import shutil
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from run_netlist_roundtrip import CONTROLS, designs, generate, run  # noqa: E402
from run_rtl_differential import Netlist  # noqa: E402

# slang parse-tree kind: (construct of Parse.lean, IEEE 1364-2005 clause of its meaning).
SUBSET = {
    "SyntaxTree": ("one source text", "12.1"),
    "CompilationUnit": ("one source text", "12.1"),
    "ModuleDeclaration": ("`module` ... `endmodule`", "12.1"),
    "ModuleHeader": ("module name and port list", "12.1"),
    "AnsiPortList": ("port list with declarations", "12.3.4"),
    "ImplicitAnsiPort": ("`input wire` or `output wire` port", "12.3.3, 12.3.4"),
    "NetPortHeader": ("`input wire` or `output wire` port", "12.3.3, 12.3.4"),
    "ImplicitType": ("no data type after `wire` or `input wire`", "4.2.1"),
    "NetDeclaration": ("`wire` declaration", "4.2.1"),
    "DataDeclaration": ("`reg` declaration", "4.2.2"),
    "RegType": ("`reg` declaration", "4.2.2"),
    "Declarator": ("declared name", "4.2.1, 4.2.2"),
    "VariableDimension": ("range `[h:0]` of a declaration", "4.3.1"),
    "RangeDimensionSpecifier": ("range `[h:0]` or part-select `[h:l]`", "4.3.1, 5.2.1"),
    "SimpleRangeSelect": ("range `[h:0]` or part-select `[h:l]`", "4.3.1, 5.2.1"),
    "ContinuousAssign": ("`assign x = e;`", "6.1.2"),
    "AssignmentExpression": ("`assign x = e;`", "6.1.2"),
    "IdentifierName": ("net name", "3.7"),
    "IdentifierSelectName": ("part-select `x[h:l]`, synchronizer pin `x[b]`", "5.2.1"),
    "ElementSelect": ("part-select `x[h:l]`, synchronizer pin `x[b]`", "5.2.1"),
    "BitSelect": ("synchronizer pin `x[b]`", "5.2.1"),
    "IntegerLiteralExpression": ("sized decimal literal `w'dv`, range bound", "3.5.1"),
    "IntegerVectorExpression": ("sized decimal literal `w'dv`", "3.5.1"),
    "ParenthesizedExpression": ("parenthesized operator", "5.1.2"),
    "UnaryBitwiseNotExpression": ("`(~a)`", "5.1.10"),
    "BinaryAndExpression": ("`(a & b)`", "5.1.10"),
    "BinaryOrExpression": ("`(a | b)`", "5.1.10"),
    "BinaryXorExpression": ("`(a ^ b)`", "5.1.10"),
    "SubtractExpression": ("`(a - b)`", "5.1.5"),
    "LessThanExpression": ("`(a < b)`", "5.1.7"),
    "EqualityExpression": ("`(a == b)`", "5.1.8"),
    "ConditionalExpression": ("`(c ? a : b)`", "5.1.13"),
    "ConditionalPredicate": ("condition of `?:` or `if`", "5.1.13, 9.4"),
    "ConditionalPattern": ("condition of `?:` or `if`", "5.1.13, 9.4"),
    "ConcatenationExpression": ("`{a, b}`", "5.1.14"),
    "HierarchyInstantiation": ("cell instance", "12.1.2"),
    "HierarchicalInstance": ("cell instance", "12.1.2"),
    "InstanceName": ("cell instance", "12.1.2"),
    "NamedPortConnection": ("`.pin(x)`", "12.3.6"),
    "ParameterValueAssignment": ("`#(.STAGES(k))`, `#(.WIDTH(w))`", "12.2.2.2"),
    "NamedParamAssignment": ("`#(.STAGES(k))`, `#(.WIDTH(w))`", "12.2.2.2"),
    "SimplePropertyExpr": ("expression of a port or parameter connection", "12.3.6"),
    "SimpleSequenceExpr": ("expression of a port or parameter connection", "12.3.6"),
    "AlwaysBlock": ("`always` of `resetBlock` or `holdBlock`", "9.9.2"),
    "TimingControlStatement": ("`@(...)` statement", "9.7.2"),
    "EventControlWithExpression": ("`@(posedge c)` or `@(posedge c or negedge r)`", "9.7.2, 9.7.4"),
    "ParenthesizedEventExpression": ("`@(posedge c)` or `@(posedge c or negedge r)`", "9.7.2, 9.7.4"),
    "SignalEventExpression": ("`posedge c`, `negedge r`", "9.7.2"),
    "BinaryEventExpression": ("event `or`", "9.7.4"),
    "SequentialBlockStatement": ("`begin` ... `end`", "9.8.1"),
    "ConditionalStatement": ("`if (!r) ... else ...`", "9.4"),
    "ElseClause": ("`if (!r) ... else ...`", "9.4"),
    "UnaryLogicalNotExpression": ("`!r` of the reset test", "5.1.9"),
    "ExpressionStatement": ("`q <= d;`", "9.2.2"),
    "NonblockingAssignmentExpression": ("`q <= d;`", "9.2.2"),
}


def parse_type(text):
    """(width, signed) of a slang type name such as `logic[31:0]`, `reg` or `bit[1:0]`."""
    match = re.fullmatch(r"(logic|reg|bit)( signed)?(?:\[(\d+):(\d+)\])?", text)
    if match is None:
        raise ValueError("type %r" % text)
    width = abs(int(match[3]) - int(match[4])) + 1 if match[3] else 1
    return width, bool(match[2])


def literal(text):
    """(width, value) of a sized literal as slang prints it."""
    match = re.fullmatch(r"(\d+)'s?([bdho])([0-9a-fA-F_]+)", text)
    if match is None:
        raise ValueError("literal %r" % text)
    base = dict(b=2, d=10, h=16, o=8)[match[2]]
    return int(match[1]), int(match[3].replace("_", ""), base)


def name_of(node):
    return node["symbol"].split(" ", 1)[1]


class Reader:
    """slang's elaborated tree of one top module, as normalized trees."""

    def __init__(self, body):
        self.problems = []
        self.ports, self.decls, self.assigns, self.regs = [], {}, {}, []
        self.instances = []
        port_names = set()
        for member in body["members"]:
            kind = member["kind"]
            if kind == "Port":
                width, signed = parse_type(member["type"])
                self.ports.append((member["direction"] == "In", width, member["name"], signed))
                port_names.add(member["name"])
            elif kind in ("Net", "Variable"):
                if member["name"] in port_names:
                    continue
                width, signed = parse_type(member["type"])
                if signed:
                    self.problems.append("%s is signed" % member["name"])
                self.decls[member["name"]] = ("reg" if kind == "Variable" else "wire", width)
            elif kind == "ContinuousAssign":
                assignment = member["assignment"]
                lhs = name_of(assignment["left"])
                if lhs in self.assigns:
                    self.problems.append("%s has two drivers" % lhs)
                self.assigns[lhs] = self.expr(assignment["right"])
            elif kind == "ProceduralBlock":
                self.regs += self.always(member)
            elif kind == "Instance":
                self.instances.append(self.instance(member))
            else:
                self.problems.append("member kind %s" % kind)

    def expr(self, node):
        """(kind, width, children...) with widths from slang's types."""
        kind = node["kind"]
        width, signed = parse_type(node["type"]) if kind != "IntegerLiteral" or "type" in node else (0, False)
        if signed:
            self.problems.append("signed expression %s" % json.dumps(node)[:120])
        if kind == "NamedValue":
            return ("ref", width, name_of(node))
        if kind == "IntegerLiteral":
            lw, value = literal(node["value"])
            return ("lit", lw, value)
        if kind == "Conversion":
            inner = node["operand"]
            if inner["kind"] == "IntegerLiteral" and parse_type(inner["type"]) == (width, signed):
                return self.expr(inner)
            return ("conversion", width, self.expr(inner))
        if kind == "BinaryOp":
            return (node["op"], width, self.expr(node["left"]), self.expr(node["right"]))
        if kind == "UnaryOp":
            return (node["op"], width, self.expr(node["operand"]))
        if kind == "ConditionalOp":
            conds = node["conditions"]
            if len(conds) != 1:
                return ("conditions", width)
            return ("?", width, self.expr(conds[0]["expr"]), self.expr(node["left"]),
                    self.expr(node["right"]))
        if kind == "Concatenation":
            return ("cat", width) + tuple(self.expr(x) for x in node["operands"])
        if kind == "RangeSelect" and node.get("selectionKind") == "Simple":
            hi, lo = (int(node[side]["constant"]) for side in ("left", "right"))
            return ("part", width, self.expr(node["value"]), hi, lo)
        if kind == "ElementSelect":
            return ("bit", width, self.expr(node["value"]), int(node["selector"]["constant"]))
        return ("unknown " + kind, width)

    def always(self, block):
        """Registers of one `always` block: (q, clock, reset or None, reset kind, value, d)."""
        body = block["body"]
        if block["procedureKind"] != "Always" or body["kind"] != "Timed":
            self.problems.append("procedural block %s" % block["procedureKind"])
            return []
        events = body["timing"]["events"] if body["timing"]["kind"] == "EventList" else [body["timing"]]
        edges = [(e["edge"], name_of(e["expr"])) for e in events]
        if not edges or edges[0][0] != "PosEdge" or len(edges) > 2 or (
                len(edges) == 2 and edges[1][0] != "NegEdge"):
            self.problems.append("event list %s" % edges)
            return []
        clock = edges[0][1]
        stmt = body["stmt"]
        if stmt["kind"] == "Block":
            stmt = stmt["body"]

        def loads(node):
            if node["kind"] == "Block":
                node = node["body"]
            items = node["list"] if node["kind"] == "List" else [node]
            out = []
            for item in items:
                expr = item["expr"]
                if item["kind"] != "ExpressionStatement" or not expr.get("isNonBlocking"):
                    self.problems.append("statement %s" % item["kind"])
                    continue
                out.append((name_of(expr["left"]), self.expr(expr["right"])))
            return out

        if stmt["kind"] == "Conditional":
            cond = stmt["conditions"][0]["expr"]
            if cond["kind"] != "UnaryOp" or cond["op"] != "LogicalNot":
                self.problems.append("reset test %s" % cond["kind"])
                return []
            reset = name_of(cond["operand"])
            if len(edges) == 2 and edges[1][1] != reset:
                self.problems.append("event list reset differs from the test")
            clears = dict(loads(stmt["ifTrue"]))
            out = []
            for q, d in loads(stmt["ifFalse"]):
                value = clears.pop(q, None)
                if value is None or value[0] != "lit":
                    self.problems.append("register %s has no reset literal" % q)
                    continue
                out.append((q, clock, reset, "asynchronous" if len(edges) == 2 else "synchronous",
                            value[1:], d))
            if clears:
                self.problems.append("reset of %s without a load" % sorted(clears))
            return out
        if len(edges) != 1:
            self.problems.append("negedge without a reset test")
        return [(q, clock, None, None, None, d) for q, d in loads(stmt)]

    def instance(self, member):
        body = member["body"]
        params = {m["name"]: int(m["value"]) for m in body["members"] if m["kind"] == "Parameter"}
        pins = {}
        for c in member["connections"]:
            expr = c["expr"]
            if expr["kind"] == "Assignment":
                expr = expr["left"]
            pins[c["port"]["name"]] = self.expr(expr)
        return dict(name=member["name"], module=body["name"], params=params, pins=pins)


def net_name(i):
    return "nl_internal_v%d" % i


def compare(net, top):
    """Disagreements between the netlist and slang's elaboration of the top module."""
    bad = list(top.problems)
    width = [v[0] for v in net.values]

    def ref(i):
        return ("ref", width[i], net_name(i))

    # Ports.
    want = [(inp, w, name, False) for inp, w, name in net.ports]
    if top.ports != want:
        bad.append("ports differ")
    # Synchronizer chains. The netlist does not mark where one chain ends and the next
    # begins when a chain feeds another, so each chain is walked back from the q net of
    # its instances for STAGES registers, as slang reads the instance.
    stages = net.stages
    value_of = {net_name(i): i for i in range(len(net.values))}
    chains, seen = [], set()
    for inst in top.instances:
        if not inst["module"].startswith("nocloom_synchronizer"):
            continue
        q = inst["pins"].get("q", ("",))
        if q[0] == "bit" and q[3] != 0:
            continue
        tail = value_of.get((q[2] if q[0] == "bit" else q)[2])
        chain, x = [], tail
        for _ in range(inst["params"].get("STAGES", 0)):
            if x not in stages or x in seen:
                bad.append("chain of %s reaches %s, which is not a free stage" % (inst["name"], x))
                break
            seen.add(x)
            chain.append(x)
            x = net.state_of[x]["next"]
        if chain:
            chains.append(chain)
    if seen != stages:
        bad.append("stages in no chain: %s" % sorted(stages - seen)[:5])
    hidden = {s for chain in chains for s in chain[1:]}
    tails = {chain[0] for chain in chains}
    # Declarations.
    want_decls = {}
    for i, (w, op, args) in enumerate(net.values):
        if i in hidden:
            continue
        want_decls[net_name(i)] = ("reg" if op == "state" and i not in tails else "wire", w)
    if top.decls != want_decls:
        missing = sorted(set(want_decls) ^ set(top.decls))[:5]
        differ = [n for n in want_decls if n in top.decls and top.decls[n] != want_decls[n]][:5]
        bad.append("declarations differ: names %s, kinds or widths %s" % (missing, differ))
    # Combinational drivers.
    want_assigns = {}
    for i, (w, op, args) in enumerate(net.values):
        if op in ("state", "clock_gate", "keep"):
            continue
        if op == "input":
            e = ("ref", w, net.ports[args[0]][2])
        elif op == "constant":
            e = ("lit", w, args[0])
        elif op == "zero_extend":
            e = ("cat", w, ("lit", w - width[args[0]], 0), ref(args[0]))
        elif op == "slice":
            offset = net.values[args[1]][2][0]
            e = ref(args[0]) if width[args[0]] == 1 else (
                "part", w, ref(args[0]), offset + w - 1, offset)
        elif op == "select":
            e = ("?", w, ref(args[0]), ref(args[1]), ref(args[2]))
        elif op == "bit_not":
            e = ("BitwiseNot", w, ref(args[0]))
        elif op == "concat":
            e = ("cat", w, ref(args[0]), ref(args[1]))
        else:
            name = dict(unsigned_less="LessThan", equal="Equality", bit_and="BinaryAnd",
                        bit_or="BinaryOr", bit_xor="BinaryXor", subtract="Subtract")[op]
            e = (name, w, ref(args[0]), ref(args[1]))
        want_assigns[net_name(i)] = e
    for p, d in net.drivers.items():
        want_assigns[net.ports[p][2]] = ref(d)
    for name in sorted(set(want_assigns) | set(top.assigns)):
        if want_assigns.get(name) != top.assigns.get(name):
            bad.append("driver of %s: netlist %s, slang %s" % (
                name, want_assigns.get(name), top.assigns.get(name)))
    # Registers outside chains.
    kind = "synchronous" if net.sync_reset else "asynchronous"
    want_regs = set()
    for s in net.states:
        if s["output"] in stages:
            continue
        reset = s["reset"]
        want_regs.add((net_name(s["output"]), net_name(s["clock"]),
                       net_name(reset[0]) if reset else None, kind if reset else None,
                       (width[s["output"]], reset[1]) if reset else None, ref(s["next"])))
    got_regs = set(top.regs)
    if len(top.regs) != len(got_regs) or got_regs != want_regs:
        bad.append("registers differ: %s" % sorted(got_regs ^ want_regs, key=str)[:3])
    # Cells.
    module = "nocloom_synchronizer_sync_reset" if net.sync_reset else "nocloom_synchronizer"
    want_cells = []
    for i, (w, op, args) in enumerate(net.values):
        if op == "clock_gate":
            want_cells.append(dict(name=net_name(i) + "_gate", module="nocloom_clock_gate", params={},
                                   pins=dict(clock_in=ref(args[0]), enable=ref(args[1]),
                                             test=ref(args[2]), clock_out=ref(i))))
        elif op == "keep":
            want_cells.append(dict(name=net_name(i) + "_keep", module="_nocloom_parity_keep",
                                   params=dict(WIDTH=w), pins=dict(d=ref(args[0]), q=ref(i))))
    for chain in chains:
        tail, head = chain[0], chain[-1]
        state = net.state_of[tail]
        if any(net.state_of[x]["clock"] != state["clock"] or net.state_of[x]["reset"] !=
               (state["reset"][0], 0) for x in chain):
            bad.append("chain %d mixes clocks or resets" % tail)
        d = net.state_of[head]["next"]
        w = width[tail]
        for b in range(w):
            suffix = "" if w == 1 else str(b)
            pin_d = ref(d) if w == 1 else ("bit", 1, ref(d), b)
            pin_q = ref(tail) if w == 1 else ("bit", 1, ref(tail), b)
            want_cells.append(dict(name=net_name(head) + "_sync" + suffix, module=module,
                                   params=dict(STAGES=len(chain)),
                                   pins=dict(clock=ref(state["clock"]), reset_n=ref(state["reset"][0]),
                                             d=pin_d, q=pin_q)))
    key = lambda c: c["name"]  # noqa: E731
    got_cells = sorted(top.instances, key=key)
    want_cells = sorted(want_cells, key=key)
    if got_cells != want_cells:
        diff = [(a, b) for a, b in zip(got_cells, want_cells) if a != b][:2]
        bad.append("cells differ (%d against %d): %s" % (len(got_cells), len(want_cells), diff))
    return bad


def count_kinds(node, counter):
    stack = [node]
    while stack:
        x = stack.pop()
        if isinstance(x, dict):
            kind = x.get("kind")
            if kind and "text" not in x and not kind.endswith(("Keyword", "Token")):
                counter[kind] += 1
            stack.extend(x.values())
        elif isinstance(x, list):
            stack.extend(x)


def check(slang, rtl, netlist, cells, out, kinds=None):
    """Elaborate one design and compare it with its netlist; the list of disagreements and a
    summary line. With `kinds`, also count the syntax kinds of the top module's text."""
    net = Netlist(netlist.read_text(encoding="utf-8"))
    out.mkdir(parents=True, exist_ok=True)
    result = run([slang, "--std", "1364-2005", "-Weverything", "-Wno-unused-but-set-net",
                  "-Wno-unused-but-set-variable", "-Wno-unused-port", "--disable-instance-caching",
                  "--top", net.name, "--diag-json", out / "diagnostics.json",
                  "--ast-json", out / "ast.json", rtl] + cells)
    diagnostics = json.loads((out / "diagnostics.json").read_text()) if (
        out / "diagnostics.json").exists() else None
    if result.returncode != 0 or diagnostics != []:
        return ["slang reports %s" % result.stdout.strip()[-600:]], ""
    if kinds is not None:
        parsed = run([slang, "--std", "1364-2005", "--parse-only", "--cst-json", out / "cst.json",
                      "--cst-json-mode", "no-trivia", rtl])
        if parsed.returncode != 0:
            return ["slang parse %s" % parsed.stdout.strip()[-300:]], ""
        count_kinds(json.loads((out / "cst.json").read_text()), kinds)
        # The tree files are large; the counts are the record.
        (out / "cst.json").write_text("")
    ast = json.loads((out / "ast.json").read_text())
    (out / "ast.json").write_text("")
    tops = [m for m in ast["design"]["members"] if m["kind"] == "Instance"]
    if len(tops) != 1 or tops[0]["name"] != net.name:
        return ["top instances %s" % [t["name"] for t in tops]], ""
    top = Reader(tops[0]["body"])
    summary = "%d ports, %d nets, %d drivers, %d registers, %d cells" % (
        len(top.ports), len(top.decls), len(top.assigns), len(top.regs), len(top.instances))
    return compare(net, top), summary


# Round-trip controls that change only bytes Lean compares and slang ignores, or that make
# the module a cell: slang has no reason to reject them.
TEXTUAL = {"extra_space", "comment_with_tool_directive", "comment_added", "comment_with_control_byte",
           "empty_always_block", "declaration_after_use", "module_named_as_cell",
           "module_named_as_keep_cell"}


# Controls for readings that only an elaborating tool sees.
EXTRA_CONTROLS = [
    ("declared_signed", "apb_simple", "v", r"\nwire \[(\d+):0\] ", r"\nwire signed [\1:0] ", None),
    ("less_on_wider_operand", "apb_simple", "v",
     r"\nwire \[(\d+):0\] (nl_internal_v\d+);(?=(?:.|\n)*\(\2 < )",
     lambda m: "\nwire [%d:0] %s;" % (int(m[1]) + 1, m[2]), None),
    ("literal_as_hexadecimal", "apb_simple", "v", r"= (\d+)'d(\d+);",
     lambda m: "= %s'h%s;" % (m[1], m[2] + "0"), None),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--cli", required=True, type=Path)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--only", default="", help="Regex of design names")
    args = parser.parse_args()
    slang = shutil.which("slang")
    if slang is None:
        sys.exit("FAIL slang is not on PATH")
    print("slang %s" % run([slang, "--version"]).stdout.strip())
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    number = 0
    while (work / ("run%d" % number)).exists():
        number += 1
    work = work / ("run%d" % number)
    work.mkdir()
    failures = []
    kinds = collections.Counter()
    users = collections.defaultdict(set)
    passed = {}
    total = time.monotonic()
    chosen = [(n, d) for n, d in designs(work) if re.search(args.only, n)]
    if not chosen:
        sys.exit("FAIL no design matches %r" % args.only)
    for name, definition in chosen:
        start = time.monotonic()
        folder = work / "designs" / name
        folder.parent.mkdir(parents=True, exist_ok=True)
        generate(args.cli, definition, folder, True)
        netlist = next(folder.glob("*.netlist.txt"))
        rtl = netlist.with_name(netlist.name[:-len(".netlist.txt")] + ".v")
        cells = sorted(p for p in folder.glob("*.v") if p != rtl)
        local = collections.Counter()
        bad, summary = check(slang, rtl, netlist, cells, work / "slang" / name, local)
        kinds.update(local)
        for kind in local:
            users[kind].add(name)
        print("%s %s: %s (%.1f s)" % ("FAIL" if bad else "PASS", name, summary,
                                     time.monotonic() - start))
        for line in bad[:10]:
            print("  ", line)
        if bad:
            failures.append(name)
        else:
            passed[name] = (rtl, netlist, cells)
    # Each control changes one construct of a passing design; the comparison must reject it.
    controls = work / "controls"
    controls.mkdir()
    for name, design, kind, pattern, replacement, _ in CONTROLS + EXTRA_CONTROLS:
        if name in TEXTUAL or design not in passed:
            continue
        rtl, netlist, cells = passed[design]
        files = dict(v=rtl, n=netlist)
        edits = pattern if kind == "vn" else [(kind, pattern, replacement)]
        texts = {k: f.read_text(encoding="utf-8") for k, f in files.items()}
        for which, find, replace in edits:
            texts[which], count = re.subn(find, replace, texts[which], count=1)
            if count != 1:
                failures.append("control %s: pattern not found" % name)
        for which in sorted({which for which, _, _ in edits}):
            mutant = controls / name / files[which].name
            mutant.parent.mkdir(parents=True, exist_ok=True)
            mutant.write_text(texts[which], encoding="utf-8")
            files[which] = mutant
        bad, _ = check(slang, files["v"], files["n"], cells, controls / name / "slang")
        print("%s control %s: %s" % ("PASS" if bad else "FAIL", name,
                                     bad[0][:200] if bad else "not rejected"))
        if not bad:
            failures.append("control %s not rejected" % name)
    print("syntax kind, count, designs, Lean construct, IEEE 1364-2005 clause")
    for kind, count in sorted(kinds.items()):
        construct, clause = SUBSET.get(kind, ("OUTSIDE THE SUBSET", "-"))
        print("%s %d %d | %s | %s" % (kind, count, len(users[kind]), construct, clause))
        if kind not in SUBSET:
            failures.append("syntax kind %s is outside the Lean subset" % kind)
    unused = sorted(set(SUBSET) - set(kinds))
    print("subset kinds the corpus does not use: %s" % (unused or "none"))
    print("checked %d designs in %.1f s" % (len(chosen), time.monotonic() - total))
    for failure in failures:
        print("FAIL", failure)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
