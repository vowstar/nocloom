"""Translate the latch cubes in an rIC3 ASCII AIGER safety certificate."""
import re


def clauses(file, circuit, ghosts, unused):
    lines = file.read_text().splitlines()
    header = lines[0].split()
    if header[0] != "aag":
        raise ValueError("expected an ASCII AIGER certificate")
    _, ni, nl, no, na, nb, *extra = (list(map(int, header[1:])) + [0] * 5)[:9]
    if no + nb != 1 or any(extra):
        raise ValueError("expected one safety property")
    pos = 1 + ni
    latches = [int(line.split()[0]) for line in lines[pos:pos + nl]]
    root = int(lines[pos + nl])
    pos += nl + 1
    gates = {}
    for line in lines[pos:pos + na]:
        out, a, b = map(int, line.split())
        if max(a, b) >= out or out in gates:
            raise ValueError("invalid certificate gate")
        gates[out] = (a, b)
    # rIC3 re-encodes the model. Its latch symbols give the original AIG literals.
    origin = {}
    for line in lines[pos + na:]:
        match = re.fullmatch(r"l(\d+) = (\d+)", line)
        if match:
            k, lit = map(int, match.groups())
            idx = lit // 2 - 1 - len(circuit.aig.inputs)
            if lit % 2 or not 0 <= idx < len(circuit.aig.latches) or k >= nl:
                raise ValueError(f"invalid latch binding: {line}")
            origin[latches[k]] = idx
    if len(origin) != nl or len(set(origin.values())) != nl:
        raise ValueError("incomplete certificate latch bindings")

    def flatten(lit, invert):
        stack = [lit]
        while stack:
            x = stack.pop()
            g = x & ~1
            if x & 1 == invert and g in gates:
                stack.extend(v ^ invert for v in gates[g])
            else:
                yield x

    result = []
    nregs = len(circuit.latch_bits)
    for term in flatten(root, 1):
        cube = list(flatten(term, 0))
        if any((x & ~1) not in origin for x in cube):
            continue  # The model's combinational bad output, not a blocked state cube.
        clause = []
        for lit in cube:
            idx = origin[lit & ~1]
            if idx >= nregs:
                g = idx - nregs
                if g == ghosts or g in unused:
                    if lit % 2 == 0:
                        break  # This cube requires a failed assumption or a tied-high data bit.
                    continue
                clause.append(["g", g, bool(lit % 2)])
            else:
                value, bit, reset = circuit.latch_bits[idx]
                clause.append([value, bit, bool((lit % 2) ^ reset)])
        else:
            result.append(clause)
    if not result:
        raise ValueError("certificate has no invariant clauses")
    return result
