#!/usr/bin/env python3
"""Split a generated netlist by the lowering steps of its verify manifest."""
import argparse
import json
from pathlib import Path


def read_netlist(text):
    module = None
    operations, dependencies, registers, drivers, rows, states = [], [], {}, [], [], {}
    for line in text.splitlines():
        fields = line.split()
        if not fields:
            continue
        if fields[0] == "module":
            module = fields[1]
        elif fields[0] == "value":
            op = fields[2]
            operations.append(op)
            rows.append(fields[1:])
            dependencies.append([] if op in {"input", "constant", "state"} else list(map(int, fields[3:])))
        elif fields[0] == "state":
            output, data, clock, *reset = map(int, fields[1:])
            registers[output] = data
            states[output] = fields[1:]
            dependencies[output] = [data, clock] + reset[:1]
        elif fields[0] == "driver":
            drivers.append(int(fields[2]))
    return module, operations, dependencies, registers, drivers, rows, states


# The AXI channels of an endpoint port. A pipe on one of them holds the port's fields.
AXI_CHANNELS = {"aw", "w", "ar", "r", "b"}


def check_manifest(text, manifest):
    """Compare every field of a verify manifest with the netlist it names. Raises ValueError,
    else returns the read netlist (read_netlist)."""
    module, operations, deps, registers, drivers, rows, states = read_netlist(text)
    if module is None or module != manifest["module"]:
        raise ValueError("The manifest and netlist must describe the same module")
    reset = next(line.split()[1] for line in text.splitlines() if line.startswith("reset "))
    if (manifest["format_version"], manifest["netlist"], manifest["map"], manifest["reset"]) != (
            1, module + ".netlist.txt", module + ".map.json", reset):
        raise ValueError("The format, file names or reset kind do not match the netlist")
    owners = manifest["origins"]
    if len(owners) != len(operations):
        raise ValueError(f"The manifest names {len(owners)} of {len(operations)} values")
    width = [int(row[0]) for row in rows]
    ports = [line.split() for line in text.splitlines() if line.startswith("port ")]
    driven = [line.split() for line in text.splitlines() if line.startswith("driver ")]
    expected = [{"name": ports[int(r[2])][3], "input": True, "width": int(ports[int(r[2])][2]),
                 "value": i} for i, r in enumerate(rows) if r[1] == "input"]
    expected += [{"name": ports[int(d[1])][3], "input": False, "width": int(ports[int(d[1])][2]),
                  "value": int(d[2])} for d in driven]
    if manifest["ports"] != expected:
        raise ValueError("The ports do not match the netlist")
    parts = manifest["parts"]
    for i in registers:
        if parts[owners[i]]["kind"] == "glue":
            raise ValueError(f"Register {i} belongs to no lowering step")
    if any(parts[owner]["kind"] == "glue" for owner in owners):
        raise ValueError("A value belongs to no lowering step")
    found = [{k: set() for k in ("registers", "clocks", "resets", "inputs", "outputs")}
             for _ in parts]
    for i in registers:
        found[owners[i]]["registers"].add(i)
        found[owners[i]]["clocks"].add(int(states[i][2]))
        found[owners[i]]["resets"].update(int(r) for r in states[i][3:4])
    for i, ds in enumerate(deps):
        for a in ds:
            if owners[a] != owners[i]:
                found[owners[i]]["inputs"].add(a)
                found[owners[a]]["outputs"].add(a)
    for i in drivers:
        found[owners[i]]["outputs"].add(i)
    # A driven wire is its driver OR a zero constant that nothing else reads: the driver, the
    # zero and the wire are in one step. An OR with a shared zero is ordinary logic.
    readers = [0] * len(rows)
    for ds in deps:
        for a in ds:
            readers[a] += 1
    for i, row in enumerate(rows):
        zero = deps[i][1] if row[1] == "bit_or" else None
        if zero is not None and rows[zero][1:3] == ["constant", "0"] and readers[zero] == 1:
            if owners[zero] != owners[i] or owners[deps[i][0]] != owners[i]:
                raise ValueError(f"Wire {i} is in another step than its driver or zero")
    for part, values in zip(parts, found):
        for field, numbers in values.items():
            if set(part[field]) != numbers:
                raise ValueError(f"The {field} of step {part['step']!r} do not match the netlist")
    steps = {part["step"] for part in parts}
    # An arbiter and its multiplexer are two steps inside one outer step.
    for part in parts:
        kind, outer = part["kind"], part["step"].rpartition(":")[0]
        twin = {"arbiter": ":multiplexer", "multiplexer": ":arbiter"}.get(kind)
        if twin and (not outer or outer + twin not in steps):
            raise ValueError(f"Step {part['step']!r} has no {twin[1:]} beside it")
    def cone(value, part):
        """The registers that `value` reads through the logic of its own part."""
        seen, todo, found = set(), [value], set()
        while todo:
            i = todo.pop()
            if i in seen or owners[i] != part:
                continue
            seen.add(i)
            if rows[i][1] == "state":
                found.add(i)
            else:
                todo.extend(deps[i])
        return found

    def gated(clock):
        """The clocks from `clock` through its clock gates to the clock port."""
        chain = [clock]
        while rows[chain[-1]][1] == "clock_gate":
            chain.append(int(rows[chain[-1]][2]))
        return chain
    for channel in manifest["channels"]:
        name = channel["name"]
        # The domain clock: a clock port, or the domain clock gate of a divided or enabled domain.
        if rows[gated(channel["clock"])[-1]][1] != "input" or (
                channel["reset"] is not None and not 0 <= channel["reset"] < len(rows)):
            raise ValueError(f"Channel {name} has no domain clock or another reset")
        kind = name.split("/", 1)[0]
        stem = (name.rsplit("/in/", 1)[0] if kind == "switch" and "/in/" in name
                else name.removesuffix("/read").rpartition("/")[0])
        # The steps of a channel's stem: the stem itself, steps inside it, and the stem
        # inside outer steps.
        within = [":" + stem + ":" in ":" + part["step"] + ":" for part in parts]
        stepped = [part for part, inside in zip(parts, within) if inside]
        if kind in ("pipe", "crossing", "adapter") and not stepped:
            raise ValueError(f"No lowering step for channel {name}")
        names = [field["name"] for field in channel["fields"]]
        # Port pipes and the source's packet and marker pipes can use private layouts.
        endpoint_layout = (stem.startswith(("pipe/source/", "pipe/target/"))
                           and stem.rpartition("/pipe/")[2] in AXI_CHANNELS)
        if stem.startswith("pipe/source/"):
            source, _, place = stem.removeprefix("pipe/").rpartition("/pipe/")
            marker = any(s.startswith(source + "/marker.") for s in manifest["signals"])
            endpoint_layout |= place.startswith("packets") or place == "issue" and marker
        if not endpoint_layout and "last" not in names:
            raise ValueError(f"Channel {name} names no transport fields")
        # The registers behind both handshake signals, each in the logic of the step that drives
        # it, run on the channel clock or a region gate of it, with the channel reset. A crossing
        # between two domains of one clock port may drive a handshake of one domain from
        # registers of the other: there only the clock port must match.
        entering = name.removesuffix("/read").endswith("/in") or kind == "switch" and "/in/" in name
        side = channel["ready"] if entering else channel["valid"]
        clock = gated(channel["clock"])
        for signal in (channel["valid"], channel["ready"]):
            crossing = ":crossing/" in ":" + parts[owners[signal]]["step"]
            for register in cone(signal, owners[signal]):
                behind = gated(int(states[register][2]))
                if crossing and clock[-1] == behind[-1]:
                    continue
                if clock[0] not in behind:
                    raise ValueError(f"Channel {name} has another clock than register {register}")
                if [int(r) for r in states[register][3:4]] not in ([], [channel["reset"]]):
                    raise ValueError(f"Channel {name} has another reset than register {register}")
        if width[channel["valid"]] != 1 or width[channel["ready"]] != 1 or not channel["fields"]:
            raise ValueError(f"Channel {name} has no 1-bit handshake or no fields")
        for field in channel["fields"]:
            if field["value"] is not None and width[field["value"]] != field["width"]:
                raise ValueError(f"Field {field['name']} of channel {name} has another width")
        # A pipe, and a switch output that arbitrates, drives the ready of its inputs and the
        # valid of its outputs. A switch output of one input passes both through.
        if kind == "pipe" or stem + ":multiplexer" in steps:
            if not within[owners[side]]:
                raise ValueError(f"Channel {name} is not driven by step {stem}")
    signals = manifest["signals"]
    if any(not 0 <= value < len(operations) for value in signals.values()):
        raise ValueError("A signal names no netlist value")
    if any(name.startswith("cut/") and "/ir/" in name for name in signals):
        raise ValueError("The signals hold a composition check binding")
    for i, part in enumerate(parts):
        if part["kind"] == "arbiter" and not any(owners[v] == i for v in signals.values()):
            raise ValueError(f"Arbiter step {part['step']!r} names no signal")
    return module, operations, deps, registers, drivers, rows, states


def partition(text, manifest):
    """One component per manifest part: its values and their reads from other parts."""
    _, operations, deps, registers, _, _, _ = check_manifest(text, manifest)
    owners = manifest["origins"]
    labels = [part["step"] or "glue" for part in manifest["parts"]]
    rows = [[owners[i], *(a for a in deps[i] if owners[a] != owners[i])]
            for i in range(len(operations))]
    return labels, rows, len(registers)


def format_cut(labels, rows):
    names = "".join(f"# {i} {name}\n" for i, name in enumerate(labels))
    return names + f"{len(labels)}\n" + "".join(" ".join(map(str, row)) + "\n" for row in rows)


def fragment(text, values):
    """The fragment of `values` (NetlistCheck/Fragment.lean): their equations, the values they
    read as width rows, and the registers among them."""
    _, operations, deps, registers, _, rows, states = read_netlist(text)
    keep = set(values)
    listed = keep | {a for i in keep for a in deps[i]}
    lines = [f"size {len(operations)}"]
    for i in sorted(listed):
        lines.append(f"v {int(i in keep and operations[i] != 'state')} {i} {' '.join(rows[i])}")
    lines += [f"s {' '.join(states[i])}" for i in sorted(keep & registers.keys())]
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("netlist", type=Path)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    labels, rows, _ = partition(args.netlist.read_text(), json.loads(args.manifest.read_text()))
    args.output.write_text(format_cut(labels, rows))


if __name__ == "__main__":
    main()
