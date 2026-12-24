"""Check crossing delay coverage against the register cones in emitted RTL."""

import argparse
from collections import Counter, defaultdict
import concurrent.futures
from copy import deepcopy
from decimal import Decimal
import json
from pathlib import Path
import re
import subprocess
import tempfile

from log_clock import definition


def designs():
    for ratio in (2, 3, 5, 8, None):
        for protocol in ("apb4", "axi4"):
            for layout in ("to_main", "to_slow"):
                design = definition(protocol, "ram", False, layout)
                if ratio is None:
                    del design["clock_domains"][1]["ratio"]
                    design["clock_domains"][1]["enable_port"] = "qualify"
                    design["enable_ports"] = [{"name": "qualify"}]
                else:
                    design["clock_domains"][1]["ratio"] = ratio
                design["clock_roots"][0]["period_ps"] = 10000
                design["reset_ports"].append({"name": "slow_reset_n"})
                design["clock_domains"][1]["reset_port"] = "slow_reset_n"
                yield f"{ratio}-{protocol}-{layout}", design

    design = definition("apb4", "ram", False, "to_slow")
    design["clock_roots"][0]["period_ps"] = 10000
    design["output"]["register_reset"] = "synchronous"
    yield "synchronous-reset", design

    yield "async", definition("apb4", "ram", False, "explicit_direct")
    design = definition("apb4", "ram", False, "explicit_direct")
    design.pop("error_logging")
    design["initiators"] = [endpoint for endpoint in design["initiators"] if endpoint["name"] == "s"]
    design["targets"] = [endpoint for endpoint in design["targets"] if endpoint["name"] == "ram"]
    design["connectivity"] = {"s": ["ram"]}
    for graph in design["topology"].values():
        for key in ("entries", "exits"):
            graph[key] = [entry for entry in graph[key] if entry["endpoint"] in ("s", "ram")]
        a, = graph["entries"]
        z, = graph["exits"]
        graph["links"] = [{"from": a["node"], "to": z["node"]}]
    for kind, fast in (("async", False), ("related", False), ("related", True),
                       ("edge_aligned", False)):
        fixture = json.loads(json.dumps(design))
        if kind == "async":
            fixture["reset_ports"].append({"name": "slow_reset_n"})
            fixture["clock_domains"][1]["reset_port"] = "slow_reset_n"
        else:
            fixture["clock_domains"] = definition("apb4", "ram")["clock_domains"]
            fixture["clock_roots"] = [{"name": "root", "clock_port": "clk", "period_ps": 10000}]
        overrides = [{"from_domain": a, "to_domain": z, "kind": kind}
                     for a, z in (("main", "slow"), ("slow", "main"))]
        for override in overrides:
            if fast:
                override.update(depth=2, fast=True)
            elif kind == "async":
                override["reset_handshake"] = True
        fixture["clock_crossings"] = overrides
        yield f"{kind}-{fast}", fixture


def async_designs():
    base = json.loads(Path(__file__).with_name("qos_inherited_level_cdc.yaml").read_text())
    yield "inherited", base
    synchronous = deepcopy(base)
    synchronous["output"]["register_reset"] = "synchronous"
    yield "inherited-synchronous-reset", synchronous

    # Two targets feed the same response switch, so response arbitration also
    # consumes the inherited level. Source s0 must narrow its request.
    design = deepcopy(base)
    design["initiators"][0]["data_width"] = 64
    design["targets"].append(dict(design["targets"][0], name="t1",
                                  mappings=[dict(base="0x10000", size="0x10000")]))
    design["topology"]["request"]["exits"].append(dict(endpoint="t1", node="B"))
    design["topology"]["response"]["entries"].append(dict(endpoint="t1", node="R"))
    design["reset_ports"].append(dict(name="b_reset_n"))
    design["clock_domains"][1]["reset_port"] = "b_reset_n"
    design["clock_crossings"] = [
        dict(from_domain=a, to_domain=z, synchronizer_stages=n, reset_handshake=True)
        for a, z, n in (("main", "b", 3), ("b", "main", 4))]
    yield "bidirectional", design
    mixed = deepcopy(design)
    del mixed["clock_domains"][1]["period_ps"]
    yield "mixed", mixed
    unknown = deepcopy(mixed)
    del unknown["clock_domains"][0]["period_ps"]
    yield "unknown", unknown

    examples = Path(__file__).resolve().parents[1] / "examples"
    yield "multi", (examples / "axi4_graph_clocked.yaml").read_text()


def register_cells(mapping, net):
    # Map each Q bit to the cell pattern used for its register in the SDC.
    names = net["netnames"]
    by_bit = {}
    for register in mapping["network"]["cdc"]["registers"]:
        if "rtl" in register:
            name = register["rtl"]
            by_bit.update((bit, name + "_reg*") for bit in names[name]["bits"])
        else:
            sync = register["synchronizer"]
            stage = sync["stage"]
            for instance in sync["instances"]:
                bit = names[instance + ".stage"]["bits"][stage]
                by_bit[bit] = f"{instance}/stage_reg[{stage}]"
    return by_bit


def register_paths(net, names, clocks, outputs):
    launches = {}
    comb = {}
    captures = [(net["ports"][name]["bits"], (name, clock), "D")
                for name, clock in outputs.items()]
    # A gate latch closes on the incoming clock. Its EN pin may be
    # inverted or qualified, so resolve its domain at the gate input.
    nets = net["netnames"]
    latches = {}
    for name, signal in nets.items():
        if name.endswith("_gate.latched"):
            clock = nets[name.removesuffix("latched") + "clock_in"]["bits"]
            latches[tuple(signal["bits"])] = (name, clocks[tuple(clock)])
    for cell in net["cells"].values():
        pins = cell["connections"]
        if "dff" in cell["type"]:
            clock = clocks[tuple(pins["CLK"])]
            for bit in pins["Q"]:
                launches[bit] = (names[bit], clock)
            for pin in ("D", "ARST", "SRST", "EN"):
                if pin in pins:
                    captures.append((pins[pin], (names[pins["Q"][0]], clock), pin))
        elif "latch" in cell["type"]:
            capture = latches[tuple(pins["Q"])]
            for pin in ("D", "EN"):
                captures.append((pins[pin], capture, pin))
        else:
            inputs = [bit for port, bits in pins.items()
                      if cell["port_directions"][port] == "input" for bit in bits]
            for port, bits in pins.items():
                if cell["port_directions"][port] == "output":
                    comb.update((bit, inputs) for bit in bits)

    cache = {}
    visiting = set()

    def reachable(bit):
        hit = cache.get(bit)
        if hit is not None:
            return hit
        if bit in launches:
            result = (launches[bit],)
            cache[bit] = result
            return result
        if bit in visiting:
            return ()
        fanin = comb.get(bit)
        if not fanin:
            cache[bit] = ()
            return ()
        visiting.add(bit)
        found = set()
        for prev in fanin:
            found.update(reachable(prev))
        visiting.remove(bit)
        result = tuple(found)
        cache[bit] = result
        return result

    for inputs, capture, pin in captures:
        kind = "async" if pin == "ARST" else "data"
        capture_domain = capture[1]
        for bit in inputs:
            for source in reachable(bit):
                if source[1] != capture_domain:
                    yield source, capture, kind


DELAY = re.compile(r"^set_(min|max)_delay (.+?) -ignore_clock_latency "
                   r"-from \[get_(cells|clocks) \{([^}]+)\}\] -to (.+)$", re.M)
PIN_SELECT = re.compile(r"\[remove_from_collection \$nocloom_(data|async)_pins "
                        r"\[remove_from_collection \$nocloom_\1_pins "
                        r"\[get_pins -of_objects \[get_cells \{([^}]+)\}\]\]\]\]")


def delay_coverage(sdc):
    result = defaultdict(set)
    for sign, bound, source_kind, sources, destinations in DELAY.findall(sdc):
        if pins := PIN_SELECT.fullmatch(destinations):
            pin, cells = pins.groups()
            result[sign].update((source_kind, a, z, pin, bound)
                                for a in sources.split() for z in cells.split())
        elif clocks := re.fullmatch(r"\[get_clocks \{([^}]+)\}\]", destinations):
            result[sign].update((source_kind, a, clocks[1], "clock", bound)
                                for a in sources.split())
    return result


def crossing_paths(mapping, net):
    definition = mapping["definition"]
    clock_bits = {tuple(net["ports"][d["clock_port"]]["bits"]): d["name"]
                  for d in definition["clock_domains"] if "edge_parent" not in d}
    divided = [d["name"] for d in definition["clock_domains"] if "edge_parent" in d]
    if divided:
        gated, = (v["bits"] for n, v in net["netnames"].items() if n.endswith("_gate.clock_out"))
        clock_bits[tuple(gated)], = divided
    # Flattened clock gates pass the domain of clock_in to clock_out.
    # Resolve cascaded gates as well. An unknown flop clock is an error.
    names = net["netnames"]
    parents = {tuple(v["bits"]): tuple(names[n.removesuffix("out") + "in"]["bits"])
               for n, v in names.items() if n.endswith("_gate.clock_out")}
    for child in parents:
        root = child
        while root not in clock_bits:
            root = parents[root]
        clock_bits[child] = clock_bits[root]
    # A physical port shared with a divider does not identify a unique
    # domain. Such related outputs are outside the async check.
    owners = defaultdict(list)
    for domain in definition["clock_domains"]:
        owners[domain["clock_port"]].append(domain["name"])
    outputs = {p["name"]: owners[p["clock"]][0] for p in mapping["ports"]
               if net["ports"][p["name"]]["direction"] == "output"
               and len(owners[p["clock"]]) == 1}
    return set(register_paths(net, register_cells(mapping, net), clock_bits, outputs))


def check_clock_groups(sdc, pairs):
    """An exception that cuts the path overrides its delay bounds."""
    assert not re.search(r"(?m)^\s*set_false_path\b", sdc), "false path"
    separated = set()
    for line in re.findall(r"(?m)^\s*set_clock_groups\b.*", sdc):
        words = line.split()
        assert "-asynchronous" in words and "-allow_paths" in words, "masked clock group"
        groups = re.findall(r"-group\s+\[get_clocks \{([^}]+)\}\]", line)
        for i, group in enumerate(groups):
            for other in groups[:i]:
                separated.update(frozenset((a, b)) for a in group.split() for b in other.split())
    assert pairs <= separated, ("missing asynchronous group", pairs - separated)


def check_paths(mapping, paths, sdc):
    coverage = delay_coverage(sdc)
    cuts = mapping["network"]["cdc"]["cuts"]
    kinds = defaultdict(set)
    for cut in cuts:
        kinds[frozenset((cut["from_domain"], cut["to_domain"]))].add(cut.get("kind", "async"))
    async_pairs = {pair for pair, kinds_here in kinds.items() if "async" in kinds_here}
    checked = Counter()
    if any("related_log" in pair for pair in kinds.values()):
        assert "set nocloom_data_pins [all_registers -data_pins]" in sdc
        assert "set nocloom_async_pins [all_registers -async_pins]" in sdc
    clock_delays = {sign: {(kind, a, z) for kind, a, z, pin, _ in rows if pin == "clock"}
                    for sign, rows in coverage.items()}
    # Walk the RTL paths even when no cut in the map mentions their domain pair.
    for (a, a_domain), (z, z_domain), pin in paths:
        for kind in kinds.get(frozenset((a_domain, z_domain)), ("async",)):
            if kind == "related_log":
                # The handover requires both bounds on the correct pin type.
                assert ("cells", a, z, pin, "0") in coverage["min"], (kind, a, z, pin, "min")
                assert any(("cells", a, z, pin, bound) in coverage["max"]
                           for bound in ("10.0", "10.000", "10")), (kind, a, z, pin, "max")
                checked[pin] += 1
                continue
            bounds = {sign for sign, endpoints in clock_delays.items()
                      if ("cells", a, z_domain) in endpoints or
                      ("clocks", a_domain, z_domain) in endpoints}
            if kind == "async":
                async_pairs.add(frozenset((a_domain, z_domain)))
                assert pin == "data" and ("cells", a, z_domain, "clock", "0") in coverage["min"], (
                    "missing min", a, z_domain, pin)
                assert ("cells", a, z_domain) in clock_delays["max"], ("missing max", a, z_domain)
            else:
                # Ordinary setup/hold or recovery/removal times related paths
                # outside the generated transfer exceptions.
                assert "set_clock_groups -asynchronous" not in sdc
                assert "set_false_path" not in sdc
                assert not bounds or bounds == {"min", "max"}, (kind, a, z, pin, bounds)
            checked[kind + (" bounded" if bounds else " clock timed")] += 1
    if async_pairs:
        check_clock_groups(sdc, async_pairs)
    assert checked, "No crossing paths reached"
    return checked


def synchronizer_depths(net):
    """Count DFF bits, including the first capture, in each flattened wrapper."""
    drivers = {}
    reset_mux = {}
    for cell in net["cells"].values():
        pins = cell["connections"]
        if "dff" in cell["type"]:
            drivers.update(zip(pins["Q"], pins["D"], strict=True))
        elif cell["type"] == "$mux":
            # A synchronous reset selects zero instead of the preceding bit.
            for y, a, b in zip(pins["Y"], pins["A"], pins["B"], strict=True):
                if a == "0" or b == "0":
                    reset_mux[y] = b if a == "0" else a

    nets = net["netnames"]
    chains = {}
    for name, signal in nets.items():
        if not name.endswith(".stage"):
            continue
        instance = name.removesuffix(".stage")
        source, = nets[instance + ".d"]["bits"]
        output, = nets[instance + ".q"]["bits"]
        # Walk from Q back to the wrapper input. A packed shift register
        # can be a single multi-bit cell after process lowering.
        chain = []
        while output != source:
            assert output not in chain, ("synchronizer loop", instance)
            chain.append(output)
            data = drivers[output]
            output = reset_mux.get(data, data) if data != source else data
        assert chain[::-1] == signal["bits"], ("broken synchronizer", instance)
        chains[instance] = (source, len(chain))
    return chains


def check_async_bounds(mapping, sdc, preserve, paths, net):
    """Recompute each source's budget, independently of the emitted delays."""
    cdc = mapping["network"]["cdc"]
    cells = {r["value"]: r["rtl"] + "_reg*" for r in cdc["registers"] if "rtl" in r}
    periods = {d["name"]: Decimal(d["period_ps"]) / 1000
               for d in mapping["definition"]["clock_domains"] if "period_ps" in d}
    for domain, period in periods.items():
        var = re.search(rf"^set nocloom_period_{re.escape(domain)} ([0-9.]+)$", sdc, re.M)
        assert var and Decimal(var[1]) == period, (domain, period)
    bounds = defaultdict(set)
    for sign, rows in delay_coverage(sdc).items():
        for kind, a, z, pin, value in rows:
            if kind == "cells" and pin == "clock":
                bounds[a, z, sign].add(value if value.startswith(("[", "$nocloom_period_")) else Decimal(value))

    def check(ref, destination, limit):
        cell = cells[ref]
        assert bounds[cell, destination, "min"] == {0}, (cell, destination, "min")
        assert bounds[cell, destination, "max"] == {limit}, (cell, destination, limit)

    chains = synchronizer_depths(net)
    stages = {r["value"]: r["synchronizer"] for r in cdc["registers"] if "synchronizer" in r}

    def depth(source, refs):
        instances = stages[refs[0]]["instances"]
        bits = net["netnames"][cells[source].removesuffix("_reg*")]["bits"]
        assert sorted(chains[i][0] for i in instances) == sorted(bits), source
        n, = {chains[i][1] for i in instances}
        assert [stages[ref]["stage"] for ref in refs] == list(range(n)), source
        assert all(stages[ref]["instances"] == instances for ref in refs), source
        return n

    for cut in cdc["cuts"]:
        if cut.get("kind", "async") != "async":
            continue
        src, dst = cut["from_domain"], cut["to_domain"]
        n = depth(cut["write_count"], cut["write_count_sync"])
        assert n == cut["synchronizer_stages"], ("write count depth", cut["name"], n)
        assert n == depth(cut["read_count"], cut["read_count_sync"]), cut["name"]
        fast = (min(periods[src], periods[dst]) if src in periods and dst in periods
                else f"[expr {{min($nocloom_period_{src}, $nocloom_period_{dst})}}]")
        window = (n * periods[dst] if dst in periods
                  else f"[expr {{{n} * $nocloom_period_{dst}}}]")
        check(cut["write_count"], dst, fast)
        check(cut["read_count"], src, fast)
        for field in cut["fields"]:
            for slot in field["storage"]:
                check(slot, dst, window)
        if level := cut.get("inherited_level"):
            check(level["send"], dst, fast)
            assert f'register {cells[level["send"]]}' in preserve.splitlines()
            assert len(set(level["slots"])) == len(level["slots"]) == cut["depth"]
            assert n == depth(level["send"], level["sync"]), cut["name"]
            for instance in stages[level["sync"][0]]["instances"]:
                assert ((cells[level["send"]], src), (f"{instance}/stage_reg[0]", dst),
                        "data") in paths
            for slot in level["slots"]:
                check(slot, dst, window)


def check_latch_and_port_paths():
    # Keep the three launch registers independent. None reaches a receiving flop.
    names = {1: "data", 2: "enable", 3: "external"}
    cells = {name: {"type": "$dff", "connections": {"CLK": [4], "Q": [bit], "D": ["0"]}}
             for bit, name in names.items()}
    cells["gate"] = {"type": "$dlatch", "connections": {"D": [1], "EN": [2], "Q": [6]}}
    latch = "test_gate.latched"
    net = {"cells": cells, "ports": {"out": {"bits": [3]}},
           "netnames": {latch: {"bits": [6]}, "test_gate.clock_in": {"bits": [5]}}}
    paths = register_paths(net, names, {(4,): "a", (5,): "b"}, {"out": "b"})
    assert set(paths) == {(("data", "a"), (latch, "b"), "data"),
                          (("enable", "a"), (latch, "b"), "data"),
                          (("external", "a"), ("out", "b"), "data")}


def check_omissions(mapping, paths, sdc, preserve, net):
    cdc = mapping["network"]["cdc"]
    cells = {r["value"]: r["rtl"] + "_reg*" for r in cdc["registers"] if "rtl" in r}
    cut = next(c for c in cdc["cuts"] if "inherited_level" in c)
    level = cut["inherited_level"]
    sources = (level["send"], level["slots"][0], cut["fields"][0]["storage"][0])

    def reject(damaged, expected):
        assert damaged != sdc
        try:
            check_paths(mapping, paths, damaged)
        except AssertionError as error:
            assert error.args[0] == expected, error
        else:
            raise AssertionError(f"missed {expected}")

    for ref in sources:
        cell = cells[ref]

        # Keep the other sources on the line and the opposite bound intact.
        def omit(match):
            group = match[4].split()
            if cell not in group or match[1] not in removed:
                return match[0]
            group.remove(cell)
            return match[0].replace(match[4], " ".join(group)) if group else ""

        for removed in (("min",), ("max",), ("min", "max")):
            expected = (("missing min", cell, cut["to_domain"], "data") if "min" in removed
                        else ("missing max", cell, cut["to_domain"]))
            reject(DELAY.sub(omit, sdc), expected)

    reject(sdc.replace("-allow_paths", "", 1), "masked clock group")
    cell = cells[level["send"]]
    reject(sdc + f"\nset_false_path -from [get_cells {{{cell}}}]\n", "false path")
    groups = {frozenset((c["from_domain"], c["to_domain"])) for c in cdc["cuts"]
              if c.get("kind", "async") == "async"}
    reject(re.sub(r"(?m)^set_clock_groups\b.*", "", sdc), ("missing asynchronous group", groups))

    wrong = deepcopy(mapping)
    bad = next(c for c in wrong["network"]["cdc"]["cuts"] if c["name"] == cut["name"])
    bad["synchronizer_stages"] += 1
    try:
        check_async_bounds(wrong, sdc, preserve, paths, net)
    except AssertionError as error:
        assert error.args[0] == ("write count depth", cut["name"], cut["synchronizer_stages"])
    else:
        raise AssertionError("accepted the wrong write count depth")


def run(cli, yosys, directory, label, design):
    work = directory / label
    work.mkdir()
    if isinstance(design, Path):
        config = design
    else:
        config = work / "design.yaml"
        config.write_text(design if isinstance(design, str) else json.dumps(design))
    generated = subprocess.run([cli, "generate", config, "--out-dir", work / "rtl",
                                "--cdc-constraints"], text=True, capture_output=True, timeout=20)
    if generated.returncode:
        if (isinstance(design, Path) and generated.returncode == 1 and
                "NCL_UNSUPPORTED_BACKEND [output.cdc_constraints]" in generated.stderr):
            return label, "no crossing"
        raise AssertionError((label, generated.stderr))
    map_file, = (work / "rtl").glob("*.map.json")
    top = map_file.name.removesuffix(".map.json")
    mapping = json.loads(map_file.read_text())
    sdc = (work / "rtl" / f"{top}.cdc.sdc").read_text()
    sources = " ".join(str(path.relative_to(work)) for path in sorted((work / "rtl").glob("*.v")))
    # The corpus includes 64-domain scale designs and complete mesh networks.
    elaboration_timeout = 600 if isinstance(design, Path) else 20
    subprocess.run([yosys, "-Q", "-q", "-p", f"read_verilog {sources}; hierarchy -top {top}; "
                    "proc; flatten; write_json net.json"], cwd=work, check=True, timeout=elaboration_timeout)
    net = json.loads((work / "net.json").read_text())["modules"][top]
    paths = crossing_paths(mapping, net)
    checked = check_paths(mapping, paths, sdc)
    preserve = (work / "rtl" / f"{top}.cdc_preserve.txt").read_text()
    if any(c.get("kind", "async") == "async" for c in mapping["network"]["cdc"]["cuts"]):
        check_async_bounds(mapping, sdc, preserve, paths, net)
    if label == "inherited":
        check_latch_and_port_paths()
        check_omissions(mapping, paths, sdc, preserve, net)
    if label in ("bidirectional", "mixed", "unknown"):
        active = [c for c in mapping["network"]["cdc"]["cuts"] if "inherited_level" in c]
        assert {c["segment"].split("/")[0] for c in active} == {"req", "rsp"}
        assert all(c["reset_handshake"] for c in active)
    return label, dict(checked)


def corpus():
    root = Path(__file__).resolve().parents[1]
    for folder in ("examples", "tests", "docs"):
        for path in sorted((root / folder).rglob("*.yaml")):
            if "schema_version" in path.read_text():
                yield str(path.relative_to(root)).replace("/", "_"), path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--yosys", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=1)
    parser.add_argument("--suite", choices=("standard", "async", "corpus"),
                        help="run one group of configurations, default to standard and async")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    args.work.mkdir(parents=True, exist_ok=True)
    directory = Path(tempfile.mkdtemp(prefix="run-", dir=args.work))
    items = []
    if args.suite in (None, "standard"):
        items.extend(designs())
    if args.suite in (None, "async"):
        items.extend(async_designs())
    if args.suite == "corpus":
        items.extend(corpus())
        assert items
    if args.jobs == 1:
        results = [run(args.cli, args.yosys, directory, label, design) for label, design in items]
    else:
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
            results = list(pool.map(
                lambda item: run(args.cli, args.yosys, directory, item[0], item[1]), items))
    for label, checked in results:
        print(label, checked, flush=True)


if __name__ == "__main__":
    main()
