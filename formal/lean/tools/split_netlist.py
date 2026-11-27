#!/usr/bin/env python3
"""Partition a generated netlist using the storage resources in its map."""
import argparse
import json
from pathlib import Path


def read_netlist(text):
    module = None
    operations, dependencies, registers, drivers = [], [], {}, []
    for line in text.splitlines():
        fields = line.split()
        if not fields:
            continue
        if fields[0] == "module":
            module = fields[1]
        elif fields[0] == "value":
            op = fields[2]
            operations.append(op)
            dependencies.append([] if op in {"input", "constant", "state"} else list(map(int, fields[3:])))
        elif fields[0] == "state":
            output, data, clock, *reset = map(int, fields[1:])
            registers[output] = data
            dependencies[output] = [data, clock] + reset[:1]
        elif fields[0] == "driver":
            drivers.append(int(fields[2]))
    return module, operations, dependencies, registers, drivers


def storage_owners(mapping, registers):
    owners = {}
    for row in mapping["network"]["storage"]:
        for signal in row["payload"] + row["control"]:
            if not signal.startswith("value/"):
                continue
            value = int(signal.removeprefix("value/"))
            if value in registers:
                existing = owners.setdefault(value, row["resource"])
                if existing != row["resource"]:
                    raise ValueError(f"Register {value} belongs to {existing} and {row['resource']}")
    return owners


def partition(text, mapping):
    module, operations, deps, registers, drivers = read_netlist(text)
    if module is None or module != mapping["module"]:
        raise ValueError("The map and netlist must describe the same module")
    storage = storage_owners(mapping, registers)
    owners = {i: f"port/{i}" for i, op in enumerate(operations) if op == "input"}
    owners.update((i, storage.get(i, f"state/{i}")) for i in registers)

    for i in drivers:
        owners.setdefault(i, f"output/{i}")
    uses = [set() for _ in operations]
    for i in registers:
        for a in deps[i]:
            uses[a].add(owners[i])

    for i in range(len(operations) - 1, -1, -1):
        op = operations[i]
        if i not in owners:
            if op == "constant":
                owners[i] = "constants"
            elif len(uses[i]) == 1:
                owners[i] = next(iter(uses[i]))
            else:
                kind = "shared" if uses[i] else "value"
                owners[i] = f"{kind}/{i}"
        if op != "state":
            for a in deps[i]:
                uses[a].add(owners[i])

    labels = sorted(set(owners.values()))
    numbers = {name: i for i, name in enumerate(labels)}
    rows = [[numbers[owners[i]], *(a for a in deps[i] if owners[a] != owners[i])]
            for i in range(len(operations))]
    return labels, rows, len(registers), len(storage)


def format_cut(labels, rows):
    names = "".join(f"# {i} {name}\n" for i, name in enumerate(labels))
    return names + f"{len(labels)}\n" + "".join(" ".join(map(str, row)) + "\n" for row in rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("netlist", type=Path)
    parser.add_argument("map", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    labels, rows, _, _ = partition(args.netlist.read_text(), json.loads(args.map.read_text()))
    args.output.write_text(format_cut(labels, rows))


if __name__ == "__main__":
    main()
