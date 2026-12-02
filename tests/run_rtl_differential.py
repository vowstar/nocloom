#!/usr/bin/env python3
"""Run generated Verilog in a simulator and its netlist in Lean on the same stimulus.

formal/lean/NetlistCheck/Sound.lean proves that the printed Verilog means the
generator's netlist under the Lean reading of the Verilog subset. This test checks
that reading against a simulator. For every design of the netlist round trip
(examples, liveness shapes and variants) it:

  1. generates the RTL and the netlist, and requires that the Lean checker accepts
     the pair, so the netlist is the meaning that check_sound gives the text;
  2. writes a constrained random stimulus from random register contents for every
     input port: data, reset ports with resets in the middle of the run, test ports,
     and a set of rising clock inputs per step;
  3. simulates the RTL with the cell models in the selected engine (NOCLOOM_SIM,
     Icarus by default), sampling every port and every register at every step and
     every declared net on every NETEVERY-th step;
  4. runs the same netlist on the same stimulus with `netlist_trace`
     (NetlistCheck/Trace.lean: `Netlist.eval`, `Split.update` at rising edges, clock
     gates and asynchronous clears), and compares the two traces value by value.

The generator's clock gates are redundant with the hold multiplexer of each register
behind them, so no stimulus can tell a wrong gate reading on its designs. Two derived
designs (`*_unheld`) load those registers from the other arm of the multiplexer in both
the RTL and the netlist; they must still pass the Lean checker.

A step sets the inputs with every clock low, samples, raises the clocks of its mask
together and lowers them again. The simulation covers the zero-delay event semantics
of these steps only: no input changes at a clock edge, no x or z after the start,
no timing. With --mutants, each mutant of the Lean reading is built and must
disagree with the recorded simulation on some design.

Lean, lake and the simulator are required: a missing tool fails. Writes only under
--work, each run in a new directory there.
"""
import argparse
import json
import random
import re
import shutil
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from run_netlist_roundtrip import ALLOWED_AXIOMS, LEAN, LEAN_FILES, designs, generate, run  # noqa: E402
import sim_engine  # noqa: E402

THEOREMS = ("NetlistCheck.check_sound", "NetlistCheck.Trace.evalAll_eq", "NetlistCheck.Trace.next_eq")
NET_BUDGET = 1_500_000


def lean_package(work, edits=(), targets=("NetlistCheck", "NetlistCheck.TraceSound", "netlist_trace",
                                         "netlist_check"), built_from=None):
    """Copy formal/lean, apply (file, old, new) edits that must each match once, and build the
    targets. With built_from, start from a copy of that package's build, so Lake rebuilds only
    the edited modules and their dependents. Returns the package root, or raises with the
    build output."""
    for tool in ("lean", "lake"):
        if shutil.which(tool) is None:
            sys.exit("FAIL %s is not on PATH" % tool)
    root = work / "lean"
    root.mkdir(parents=True, exist_ok=True)
    for name in LEAN_FILES:
        source = LEAN / name
        if source.is_dir():
            sim_engine.copy_tree(source, root / name, dirs_exist_ok=True)
        else:
            sim_engine.copy_file(source, root / name, stat=True)
    if built_from is not None:
        sim_engine.copy_tree(built_from / ".lake", root / ".lake")
    for name, old, new in edits:
        path = root / "NetlistCheck" / name
        text = path.read_text(encoding="utf-8")
        if text.count(old) != 1:
            raise RuntimeError("mutant edit does not match once in %s: %r" % (name, old))
        path.write_text(text.replace(old, new), encoding="utf-8")
    built = run(["lake", "build", *targets], cwd=root)
    if built.returncode != 0:
        raise RuntimeError(built.stdout)
    return root


def check_axioms(root):
    probe = root / "axioms.lean"
    probe.write_text("import NetlistCheck\nimport NetlistCheck.TraceSound\n" + "".join(
        "#print axioms %s\n" % name for name in THEOREMS), encoding="utf-8")
    printed = run(["lake", "env", "lean", probe], cwd=root)
    for name in THEOREMS:
        found = re.search(r"'%s' depends on axioms: \[([^\]]*)\]" % re.escape(name), printed.stdout)
        names = {n.strip() for n in found.group(1).split(",")} if found else None
        if printed.returncode != 0 or names is None or names - ALLOWED_AXIOMS:
            print(printed.stdout)
            sys.exit("FAIL axioms of %s: %s" % (name, names))
    print("PASS %s use only %s" % (", ".join(THEOREMS), sorted(ALLOWED_AXIOMS)))


class Netlist:
    """The netlist text (docs/netlist.md), read independently of Lean."""

    def __init__(self, text):
        self.ports, self.values, self.states, self.drivers, self.stages = [], [], [], {}, set()
        self.sync_reset = None
        for line in text.splitlines():
            words = line.split()
            if not words or line.startswith("#"):
                continue
            kind, args = words[0], words[1:]
            if kind == "reset":
                self.sync_reset = args[0] == "synchronous"
            elif kind == "module":
                self.name = args[0]
            elif kind == "port":
                self.ports.append((args[0] == "input", int(args[1]), args[2]))
            elif kind == "value":
                self.values.append((int(args[0]), args[1], [int(a) for a in args[2:]]))
            elif kind == "state":
                nums = [int(a) for a in args]
                self.states.append(dict(output=nums[0], next=nums[1], clock=nums[2],
                                        reset=(nums[3], nums[4]) if len(nums) == 5 else None))
            elif kind == "driver":
                self.drivers[int(args[0])] = int(args[1])
            elif kind == "synchronizer":
                self.stages.add(int(args[0]))
        self.state_of = {s["output"]: s for s in self.states}

    def input_port(self, value):
        width, op, args = self.values[value]
        return args[0] if op == "input" else None

    def root(self, value):
        width, op, args = self.values[value]
        return args[0] if op == "input" else self.root(args[0])


def chains(rtl, net):
    """Synchronizer instances of the RTL: {state value: (instance per bit, stage index)}."""
    found = {}
    pattern = re.compile(r"^nocloom_synchronizer(?:_sync_reset)? #\(\.STAGES\((\d+)\)\) (\S+) "
                         r"\(\.clock\(\w+\), \.reset_n\(\w+\), \.d\([^)]*\), "
                         r"\.q\(nl_internal_v(\d+)(?:\[(\d+)\])?\)\);$", re.M)
    for match in pattern.finditer(rtl):
        stages, inst, tail = int(match[1]), match[2], int(match[3])
        bit = int(match[4]) if match[4] else 0
        value = tail
        for step in range(stages):
            found.setdefault(value, {})[bit] = (inst, stages - 1 - step)
            value = net.state_of[value]["next"]
    return found


def unheld(netlist_text, rtl_text):
    """Load every register behind a clock gate from the arm of its hold multiplexer that is
    not the register itself, in both texts. The generator's gates are redundant with those
    multiplexers; without them the gate alone decides whether a register loads."""
    net = Netlist(netlist_text)
    gates = {i for i, (w, op, a) in enumerate(net.values) if op == "clock_gate"}
    changes = {}
    for s in net.states:
        width, op, args = net.values[s["next"]]
        if s["clock"] in gates and s["output"] not in net.stages and op == "select":
            c, x, y = args
            if s["output"] in (x, y) and x != y:
                changes[s["output"]] = (s["next"], y if x == s["output"] else x)
    if not changes:
        raise RuntimeError("no register behind a clock gate holds through a multiplexer")
    lines = netlist_text.split("\n")
    for k, line in enumerate(lines):
        words = line.split(" ")
        if words[0] == "state" and int(words[1]) in changes:
            words[2] = str(changes[int(words[1])][1])
            lines[k] = " ".join(words)
    for out, (old, new) in changes.items():
        rtl_text, count = re.subn(r"(?m)^( +nl_internal_v%d <= nl_internal_v)%d;$" % (out, old),
                                  r"\g<1>%d;" % new, rtl_text)
        if count != 1:
            raise RuntimeError("register %d: %d loads in the RTL" % (out, count))
    return "\n".join(lines), rtl_text, len(changes)


def stimulus(net, steps, seed):
    """(plan lines without signals, stimulus lines, init {value: int}, inputs, clocks)."""
    rng = random.Random(seed)
    clocks = sorted({net.root(s["clock"]) for s in net.states})
    clock_values = {i for i, (w, op, a) in enumerate(net.values) if op == "input" and a[0] in clocks}
    for i, (w, op, args) in enumerate(net.values):
        operands = [] if op in ("input", "constant", "state", "clock_gate") else (
            args[:1] if op == "slice" else args)
        if any(a in clock_values for a in operands) or (
                op == "clock_gate" and any(a in clock_values for a in args[1:])):
            raise RuntimeError("clock input value %d is read as data" % i)
    if any(s["reset"] and s["reset"][0] in clock_values for s in net.states) or any(
            s["next"] in clock_values for s in net.states):
        raise RuntimeError("a clock input is read as data")
    resets = sorted({net.input_port(s["reset"][0]) for s in net.states
                     if s["reset"] and net.input_port(s["reset"][0]) is not None})
    tests = sorted({net.input_port(a[2]) for w, op, a in net.values
                    if op == "clock_gate" and net.input_port(a[2]) is not None})
    inputs = [p for p, (inp, w, n) in enumerate(net.ports) if inp and p not in clocks]
    init = {}
    for s in net.states:
        width = net.values[s["output"]][0]
        init[s["output"]] = rng.getrandbits(width)
    current = {p: rng.getrandbits(net.ports[p][1]) for p in inputs}
    held = {p: 0 for p in resets + tests}
    bias = {}
    lines = []
    for k in range(steps):
        if k % 32 == 0:
            bias = {p: rng.choice((0.1, 0.5, 0.9)) for p in inputs}
        for p in inputs:
            width = net.ports[p][1]
            if p in resets:
                # Registers start from random values; every reset falls once in the middle
                # of the run and at random times besides.
                if steps // 3 <= k < steps // 3 + 3:
                    current[p] = 0
                elif held[p] > 0:
                    held[p] -= 1
                    current[p] = 0
                elif rng.random() < 0.03:
                    held[p] = rng.randint(0, 4)
                    current[p] = 0
                else:
                    current[p] = 1
            elif p in tests:
                if held[p] > 0:
                    held[p] -= 1
                elif rng.random() < 0.05:
                    held[p] = rng.randint(0, 3)
                    current[p] = 1
                else:
                    current[p] = 0
            elif width == 1:
                current[p] = int(rng.random() < bias[p])
            elif rng.random() < 0.4:
                kind = rng.randrange(6)
                top = (1 << width) - 1
                current[p] = (rng.getrandbits(width), 0, top, rng.getrandbits(width) | 1 << width - 1,
                              rng.randrange(4), 1 << rng.randrange(width))[kind]
        if len(clocks) == 1:
            mask = int(rng.random() < 0.95)
        else:
            mask = sum(1 << j for j in range(len(clocks)) if rng.random() < 0.6)
            if mask == 0 and rng.random() < 0.95:
                mask = 1 << rng.randrange(len(clocks))
        lines.append(" ".join("%x" % x for x in [mask] + [current[p] for p in inputs]))
    return lines, init, inputs, clocks, resets, tests


def bench(net, top, steps, net_every, init, inputs, clocks, always, nets, chain):
    """The testbench text and the Verilog expression of each sampled signal."""
    def expr(sig):
        kind, index = sig[0], int(sig[1:])
        if kind == "p":
            return net.ports[index][2]
        if index in chain:
            bits = chain[index]
            parts = ["dut.%s.stage[%d]" % bits[b] for b in sorted(bits, reverse=True)]
            return parts[0] if len(parts) == 1 else "{" + ", ".join(parts) + "}"
        return "dut.nl_internal_v%d" % index

    out = ["`timescale 1ns/1ns", "module tb;"]
    for inp, width, name in net.ports:
        rng = "" if width == 1 else "[%d:0] " % (width - 1)
        out.append("  %s %s%s;" % ("reg" if inp else "wire", rng, name))
    out.append("  reg [%d:0] mask;" % max(len(clocks) - 1, 0))
    out.append("  integer fd, fo, k, r;")
    out.append("  %s dut (%s);" % (top, ", ".join(".%s(%s)" % (n, n) for _, _, n in net.ports)))
    out.append("  initial begin")
    out.append('    fd = $fopen("stim.hex", "r");')
    out.append('    fo = $fopen("trace.txt", "w");')
    out.append("    #1;")
    for p in clocks:
        out.append("    %s = 1'b0;" % net.ports[p][2])
    for value in sorted(init):
        width = net.values[value][0]
        if value in chain:
            for bit, (inst, stage) in sorted(chain[value].items()):
                out.append("    dut.%s.stage[%d] = 1'b%d;" % (inst, stage, init[value] >> bit & 1))
        else:
            out.append("    dut.nl_internal_v%d = %d'h%x;" % (value, width, init[value]))
    out.append("    for (k = 0; k < %d; k = k + 1) begin" % steps)
    out.append('      r = $fscanf(fd, "%h", mask);')
    for p in inputs:
        out.append('      r = $fscanf(fd, "%%h", %s);' % net.ports[p][2])
    out.append("      #1;")

    def dump(tag, sigs):
        lines = ['      $fwrite(fo, "%s%%0d", k);' % tag]
        for start in range(0, len(sigs), 128):
            part = sigs[start:start + 128]
            lines.append('      $fwrite(fo, "%s", %s);' % (" %h" * len(part), ", ".join(map(expr, part))))
        lines.append('      $fwrite(fo, "\\n");')
        return lines

    out += dump("S", always)
    if nets:
        out.append("      if (k %% %d == 0) begin" % net_every)
        out += dump("N", nets)
        out.append("      end")
    out.append("      #1;")
    for j, p in enumerate(clocks):
        out.append("      %s = mask[%d];" % (net.ports[p][2], j))
    out.append("      #1;")
    for p in clocks:
        out.append("      %s = 1'b0;" % net.ports[p][2])
    out.append("      #1;")
    out.append("    end")
    out.append("    $fclose(fo);")
    out.append('    $display("TRACE_DONE");')
    out.append("    $finish;")
    out.append("  end")
    out.append("endmodule")
    return "\n".join(out) + "\n"


def compare(expected, observed, always, nets):
    """(values compared, list of disagreements)."""
    count, bad = 0, []
    with expected.open() as a, observed.open() as b:
        for number, (x, y) in enumerate(zip(a, b)):
            xs, ys = x.split(), y.split()
            if not xs or not ys or xs[0] != ys[0] or len(xs) != len(ys):
                bad.append("line %d: shape differs: %s / %s" % (number, x[:60], y[:60]))
                break
            sigs = always if xs[0][0] == "S" else nets
            for sig, u, v in zip(sigs, xs[1:], ys[1:]):
                count += 1
                if re.fullmatch(r"[0-9a-f]+", v) is None or int(u, 16) != int(v, 16):
                    if len(bad) < 20:
                        bad.append("%s %s: lean %s, simulator %s" % (xs[0], sig, u, v))
                    elif len(bad) == 20:
                        bad.append("...")
        rest_a, rest_b = a.read(), b.read()
        if rest_a or rest_b:
            bad.append("traces differ in length")
    return count, bad


def prepare(name, definition, args, root, work):
    """Generate, check, and simulate one design. Returns a record for the comparisons."""
    folder = work / "designs" / name
    folder.parent.mkdir(parents=True, exist_ok=True)
    generate(args.cli, definition, folder, True)
    netlist = next(folder.glob("*.netlist.txt"))
    rtl_path = netlist.with_name(netlist.name[:-len(".netlist.txt")] + ".v")
    if name.endswith(DERIVED):
        text, rtl_text, _ = unheld(netlist.read_text(encoding="utf-8"),
                                   rtl_path.read_text(encoding="utf-8"))
        netlist.write_text(text, encoding="utf-8")
        rtl_path.write_text(rtl_text, encoding="utf-8")
    checker = root / ".lake" / "build" / "bin" / "netlist_check"
    checked = run([checker, rtl_path, netlist])
    if checked.returncode != 0:
        raise RuntimeError("netlist_check: " + checked.stdout.strip())
    net = Netlist(netlist.read_text(encoding="utf-8"))
    rtl = rtl_path.read_text(encoding="utf-8")
    chain = chains(rtl, net)
    if set(chain) != net.stages:
        raise RuntimeError("synchronizer instances do not cover the stages")
    steps = args.steps if len(net.values) < 60000 else max(args.steps // 2, 2)
    seed = "%s:%d" % (name, args.seed)
    lines, init, inputs, clocks, resets, tests = stimulus(net, steps, seed)
    regs = sorted(init)
    always = ["p%d" % p for p in range(len(net.ports))] + ["v%d" % v for v in regs]
    hidden = {v for v in chain if v not in {int(m) for m in re.findall(
        r"\.q\(nl_internal_v(\d+)", rtl)}}
    nets = ["v%d" % i for i, (w, op, a) in enumerate(net.values)
            if op != "state" and i not in hidden]
    samples = max(1, min(steps, NET_BUDGET // max(len(nets), 1)))
    net_every = max(1, -(-steps // samples))
    sim = work / "sim" / name
    sim.mkdir(parents=True, exist_ok=True)
    (sim / "stim.hex").write_text("\n".join(lines) + "\n", encoding="ascii")
    plan = ["plan 1", "inputs " + " ".join(map(str, inputs)), "clocks " + " ".join(map(str, clocks)),
            "steps %d" % steps, "netevery %d" % net_every, "always " + " ".join(always),
            "nets " + " ".join(nets)] + ["init %d %x" % (v, init[v]) for v in regs] + ["end"]
    (sim / "plan.txt").write_text("\n".join(plan) + "\n", encoding="ascii")
    # The top module and every cell model the generator wrote beside it.
    cells = sorted(p for p in folder.glob("*.v") if p != rtl_path)
    (sim / "network.v").write_text("".join(p.read_text(encoding="utf-8") for p in [rtl_path] + cells),
                                   encoding="utf-8")
    (sim / "tb.sv").write_text(bench(net, net.name, steps, net_every, init, inputs, clocks,
                                     always, nets, chain), encoding="utf-8")
    start = time.monotonic()
    simulation = sim_engine.Simulation(sim, "network.v", compile_timeout=args.timeout,
                                       run_timeout=args.timeout, success=("TRACE_DONE",))
    result = simulation.run()
    if result.returncode != 0:
        raise RuntimeError("simulation failed; see %s" % (sim / "simulation.log"))
    sim_seconds = time.monotonic() - start
    return dict(name=name, netlist=netlist, sim=sim, always=always, nets=nets, steps=steps,
                net_every=net_every, clocks=len(clocks), resets=len(resets), tests=len(tests),
                values=len(net.values), registers=len(regs), ports=len(net.ports),
                sim_seconds=sim_seconds, engine=simulation.engine)


def evaluate(root, record, tag):
    """Run netlist_trace of one Lean package on a recorded design; (compared, bad, seconds)."""
    sim = record["sim"]
    expected = sim / ("lean-%s.txt" % tag)
    coverage = sim / ("coverage-%s.txt" % tag)
    start = time.monotonic()
    result = run([root / ".lake" / "build" / "bin" / "netlist_trace", record["netlist"],
                  sim / "plan.txt", sim / "stim.hex", expected, coverage])
    seconds = time.monotonic() - start
    if result.returncode != 0:
        return 0, ["netlist_trace: " + result.stdout.strip()], seconds
    count, bad = compare(expected, sim / "trace.txt", record["always"], record["nets"])
    return count, bad, seconds


# Designs of the corpus that also run with registers behind clock gates unheld.
DERIVED = "_unheld"
UNHELD = ("apb_simple", "cross_tree_apb")

# (name, file, old, new): each mutant changes one reading of the Lean semantics. A file of
# "Netlist.lean+Verilog.lean" also applies the second (old, new) pair to Verilog.lean: the
# netlist and the Verilog subset then share one misreading, which check_sound still proves.
MUTANTS = [
    ("slice_offset_plus_one", "Netlist.lean", "BitVec.extractLsb' (N.lit o) w",
     "BitVec.extractLsb' (N.lit o + 1) w"),
    ("signed_less", "Netlist.lean+Verilog.lean",
     ("| .ult a b => if (bv (N.width a) (arg a)).ult (bv (N.width a) (arg b)) then 1 else 0",
      "  | .lt, x, y => (1, if x < y then 1 else 0)"),
     ("| .ult a b => if (bv (N.width a) (arg a)).slt (bv (N.width a) (arg b)) then 1 else 0",
      "  | .lt, x, y => (1, if (BitVec.ofNat w x).slt (BitVec.ofNat w y) then 1 else 0)")),
    ("saturating_subtract", "Netlist.lean", "| .sub a b => (bv w (arg a) - bv w (arg b)).toNat",
     "| .sub a b => (bv w (arg a)).toNat - (bv w (arg b)).toNat"),
    ("sign_extend", "Netlist.lean", "| .zext a => (BitVec.setWidth w (bv (N.width a) (arg a))).toNat",
     "| .zext a => (BitVec.signExtend w (bv (N.width a) (arg a))).toNat"),
    ("concat_swapped", "Netlist.lean",
     "| .concat a b => (bv (N.width a) (arg a) ++ bv (N.width b) (arg b)).toNat",
     "| .concat a b => (bv (N.width b) (arg b) ++ bv (N.width a) (arg a)).toNat"),
    ("select_arms_swapped", "Netlist.lean",
     "if bv 1 (arg c) = 1#1 then (bv w (arg a)).toNat else (bv w (arg b)).toNat",
     "if bv 1 (arg c) = 1#1 then (bv w (arg b)).toNat else (bv w (arg a)).toNat"),
    ("logical_not", "Netlist.lean", "| .not a => (~~~bv w (arg a)).toNat",
     "| .not a => if arg a = 0 then 1 else 0"),
    ("equal_drops_top_bit", "Netlist.lean",
     "| .eq a b => if bv (N.width a) (arg a) = bv (N.width a) (arg b) then 1 else 0",
     "| .eq a b => if bv (N.width a - 1) (arg a) = bv (N.width a - 1) (arg b) then 1 else 0"),
    ("xor_as_or", "Netlist.lean", "| .xor a b => (bv w (arg a) ^^^ bv w (arg b)).toNat",
     "| .xor a b => (bv w (arg a) ||| bv w (arg b)).toNat"),
    ("reset_active_high", "Split.lean", "| some (r, init) => if read r = 0 then init else read s.next",
     "| some (r, init) => if read r = 1 then init else read s.next"),
    ("reset_below_clock", "Split.lean", "| some (r, init) => if read r = 0 then init else read s.next",
     "| some (r, init) => read s.next"),
    ("reset_to_zero", "Trace.lean", "| some ⟨_, _, _, some (r, init)⟩ => if val r = 0 then init else at! regs i",
     "| some ⟨_, _, _, some (r, init)⟩ => if val r = 0 then 0 else at! regs i"),
    ("no_asynchronous_clear", "Trace.lean", "if regs' == regs then some (regs, val) else settle N inp fuel regs'",
     "some (regs, val)"),
    ("blocking_assignment", "Trace.lean",
     "    | some s => if clockRises N val rise s.clock then Split.update val s else at! regs i",
     "    | some s => if clockRises N val rise s.clock then Split.update (fun j => match stateAt N j "
     "with | some r => if j != i && clockRises N val rise r.clock then Split.update val r else val j "
     "| none => val j) s else at! regs i"),
    ("gate_ignores_test", "Trace.lean", "(val e ||| val t) % 2 == 1", "val e % 2 == 1"),
    ("gate_ignores_enable", "Trace.lean", "(val e ||| val t) % 2 == 1", "true"),
    ("any_clock_edge", "Trace.lean", "  | some ⟨_, .input p⟩ => rise p",
     "  | some ⟨_, .input _⟩ => true"),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--cli", required=True, type=Path)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--only", default="", help="Regex of design names")
    parser.add_argument("--steps", type=int, default=300)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--timeout", type=float, default=1800)
    parser.add_argument("--mutants", action="store_true")
    parser.add_argument("--mutant-only", default="", help="Regex of mutant names")
    parser.add_argument("--mutant-proofs", action="store_true",
                        help="Also record whether check_sound builds with each mutant")
    parser.add_argument("--jobs", type=int, default=1)
    args = parser.parse_args()
    sim_engine.selection()
    if sim_engine.selection() == "iverilog" and not shutil.which("iverilog"):
        sys.exit("FAIL iverilog is not on PATH")
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    number = 0
    while (work / ("run%d" % number)).exists():
        number += 1
    work = work / ("run%d" % number)
    work.mkdir()
    start = time.monotonic()
    root = lean_package(work)
    check_axioms(root)
    print("PASS lean build (%.1f s)" % (time.monotonic() - start))
    failures, records = [], []
    corpus = designs(work)
    corpus += [(n + DERIVED, d) for n, d in corpus if n in UNHELD]
    chosen = [(n, d) for n, d in corpus if re.search(args.only, n)]
    if not chosen:
        sys.exit("FAIL no design matches %r" % args.only)

    def one(item):
        try:
            record = prepare(item[0], item[1], args, root, work)
        except (RuntimeError, subprocess.TimeoutExpired, OSError) as error:
            return "%s: %s" % (item[0], error)
        count, bad, seconds = evaluate(root, record, "base")
        record.update(compared=count, lean_seconds=seconds, disagreements=bad)
        return record

    if args.jobs > 1:
        with ThreadPoolExecutor(args.jobs) as pool:
            outcomes = list(pool.map(one, chosen))
    else:
        outcomes = [one(item) for item in chosen]
    report = []
    for outcome in outcomes:
        if isinstance(outcome, str):
            failures.append(outcome)
            print("FAIL", outcome)
            continue
        count, bad = outcome["compared"], outcome["disagreements"]
        records.append(outcome)
        print("%s %s: %d steps, %d clocks, %d registers, %d values compared, sim %.1f s, lean %.1f s"
              % ("FAIL" if bad else "PASS", outcome["name"], outcome["steps"], outcome["clocks"],
                 outcome["registers"], count, outcome["sim_seconds"], outcome["lean_seconds"]))
        for line in bad:
            print("  ", line)
        if bad:
            failures.append(outcome["name"])
        report.append({k: (str(v) if isinstance(v, Path) else v) for k, v in outcome.items()})
    if args.mutants:
        for name, path, old, new in MUTANTS:
            if not re.search(args.mutant_only, name):
                continue
            folder = work / "mutants" / name
            built = time.monotonic()
            try:
                edits = list(zip(path.split("+"), old, new)) if "+" in path else [(path, old, new)]
                mutant = lean_package(folder, edits, ("netlist_trace",), root)
            except RuntimeError as error:
                failures.append("mutant %s does not build: %s" % (name, str(error)[-400:]))
                continue
            # Whether check_sound and the evaluator's proofs still hold with the mutated reading.
            proof = None
            if args.mutant_proofs:
                proof = run(["lake", "build", "NetlistCheck", "NetlistCheck.TraceSound"],
                            cwd=mutant).returncode == 0
            with ThreadPoolExecutor(max(args.jobs, 1)) as pool:
                verdicts = list(pool.map(lambda r, m=mutant, n=name: evaluate(m, r, n)[1], records))
            caught = [r["name"] for r, bad in zip(records, verdicts) if bad]
            print("%s mutant %s: caught by %d of %d designs %s%s, %.1f s" % (
                "PASS" if caught else "FAIL", name, len(caught), len(records), caught[:4],
                "" if proof is None else ", proofs %s" % ("build" if proof else "fail"),
                time.monotonic() - built))
            report.append(dict(mutant=name, file=path, caught=caught, proof_builds=proof))
            if not caught:
                failures.append("mutant %s not caught" % name)
    (work / "report.json").write_text(json.dumps(report, indent=1) + "\n", encoding="utf-8")
    print("%d designs in %.1f s" % (len(records), time.monotonic() - start))
    for failure in failures:
        print("FAIL", failure)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
