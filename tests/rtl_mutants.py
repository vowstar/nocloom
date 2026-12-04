"""Faults for the negative controls of tests/run_rtl_proof.py.

Each fault changes the generated Verilog and its netlist text in the same way,
so the two still agree, and yields (name, refinement map, Verilog, netlist).
"""
import copy
import re


def set_next(rtl, netlist, reg, new):
    """Make register `reg` load value `new`, in both texts."""
    row, = (line for line in netlist.splitlines() if line.startswith(f"state {reg} "))
    _, _, nxt, clock, reset, init = row.split()
    line = f"    nl_internal_v{reg} <= nl_internal_v{nxt};\n"
    if rtl.count(line) != 1:
        raise RuntimeError(f"Did not find the update of {reg}")
    return (rtl.replace(line, f"    nl_internal_v{reg} <= nl_internal_v{new};\n"),
            netlist.replace(row + "\n", f"state {reg} {new} {clock} {reset} {init}\n"))


def set_reset_value(rtl, netlist, reg, value):
    """Change the reset value of a one-bit register, in both texts."""
    row, = (line for line in netlist.splitlines() if line.startswith(f"state {reg} "))
    fields = row.split()
    line = f"    nl_internal_v{reg} <= 1'd{fields[5]};\n"
    if rtl.count(line) != 1:
        raise RuntimeError(f"Did not find the reset of {reg}")
    fields[5] = str(value)
    return (rtl.replace(line, f"    nl_internal_v{reg} <= 1'd{value};\n"),
            netlist.replace(row + "\n", " ".join(fields) + "\n"))


def set_operation(rtl, netlist, value, old, new):
    """Change a two-operand bitwise operation of `value`, in both texts."""
    rows = netlist.splitlines()
    index = [k for k, line in enumerate(rows) if line.startswith("value ")][value]
    fields = rows[index].split()
    names = {"bit_or": "|", "bit_and": "&", "bit_xor": "^"}
    if fields[2] != old:
        raise RuntimeError(f"Value {value} is {fields[2]}, not {old}")
    a, b = fields[3:5]
    line = f"assign nl_internal_v{value} = (nl_internal_v{a} {names[old]} nl_internal_v{b});\n"
    if rtl.count(line) != 1:
        raise RuntimeError(f"Did not find the driver of {value}")
    rows[index] = " ".join(fields[:2] + [new] + fields[3:])
    changed = f"assign nl_internal_v{value} = (nl_internal_v{a} {names[new]} nl_internal_v{b});\n"
    return (rtl.replace(line, changed),
            "\n".join(rows) + ("\n" if netlist.endswith("\n") else ""))


def hold_low(rtl, netlist, port_name, zero):
    """Replace the second operand of the AND that drives `port_name` with zero,
    in both texts, so the circuit itself never sees the handshake."""
    rows = netlist.splitlines()
    ports = [line.split() for line in rows if line.startswith("port ")]
    port = next(i for i, p in enumerate(ports) if p[3] == port_name)
    value = int(next(line for line in rows if line.startswith(f"driver {port} ")).split()[2])
    index = [k for k, line in enumerate(rows) if line.startswith("value ")][value]
    fields = rows[index].split()
    if fields[2] != "bit_and":
        raise RuntimeError(f"{port_name} is not driven by an AND")
    a, b = fields[3:5]
    line = f"assign nl_internal_v{value} = (nl_internal_v{a} & nl_internal_v{b});\n"
    if rtl.count(line) != 1:
        raise RuntimeError(f"Did not find the driver of {value}")
    rows[index] = " ".join(fields[:4] + [str(zero)])
    held = f"assign nl_internal_v{value} = (nl_internal_v{a} & nl_internal_v{zero});\n"
    return (rtl.replace(line, held),
            "\n".join(rows) + ("\n" if netlist.endswith("\n") else ""))


def port_index(netlist, name):
    ports = [line.split() for line in netlist.splitlines() if line.startswith("port ")]
    return next(i for i, p in enumerate(ports) if p[3] == name)


def driver_of(netlist, name):
    port = port_index(netlist, name)
    row, = (line for line in netlist.splitlines() if line.startswith(f"driver {port} "))
    return int(row.split()[2])


def set_driver(rtl, netlist, name, value):
    """Drive output port `name` from value `value` of the same width, in both texts."""
    port = port_index(netlist, name)
    old = driver_of(netlist, name)
    line = f"assign {name} = nl_internal_v{old};\n"
    if rtl.count(line) != 1:
        raise RuntimeError(f"Did not find the driver of {name}")
    return (rtl.replace(line, f"assign {name} = nl_internal_v{value};\n"),
            netlist.replace(f"driver {port} {old}\n", f"driver {port} {value}\n"))


def set_reset(rtl, netlist, reg, value):
    """Change the reset value of register `reg`, in both texts."""
    row, = (line for line in netlist.splitlines() if line.startswith(f"state {reg} "))
    fields = row.split()
    width = [line.split() for line in netlist.splitlines() if line.startswith("value ")][reg][1]
    line = f"    nl_internal_v{reg} <= {width}'d{fields[5]};\n"
    if rtl.count(line) != 1:
        raise RuntimeError(f"Did not find the reset of {reg}")
    fields[5] = str(value)
    return (rtl.replace(line, f"    nl_internal_v{reg} <= {width}'d{value};\n"),
            netlist.replace(row + "\n", " ".join(fields) + "\n"))


def first_mutants(mapping, rtl, netlist):
    """Negative controls: context, payload, address, ID, data, strobe, response
    and handshake faults in both texts, and faults of the refinement map."""
    values = [line.split() for line in netlist.splitlines() if line.startswith("value ")]
    const = lambda w, k: next(i for i, v in enumerate(values)
                              if v[1:] == [str(w), "constant", str(k)])
    one, zero = const(1, 1), const(1, 0)
    S, T = f"nl_i_{mapping['initiator']}_", f"nl_t_{mapping['target']}_"
    d = lambda name: driver_of(netlist, name)
    read, write = mapping["context_count"], mapping["transactions"]["write_count"]
    yield "read_context_never_clears", mapping, *set_next(rtl, netlist, read, one)
    yield "write_context_never_clears", mapping, *set_next(rtl, netlist, write, one)
    yield "read_context_never_changes", mapping, *set_next(rtl, netlist, read, read)
    yield "write_context_never_changes", mapping, *set_next(rtl, netlist, write, write)
    yield "read_context_resets_to_one", mapping, *set_reset_value(rtl, netlist, read, 1)
    lane = mapping["transactions"]["request_payload"][0][1]
    yield "request_lane_or_to_and", mapping, *set_operation(rtl, netlist, int(values[lane][3]),
                                                            "bit_or", "bit_and")
    yield "target_rready_held_low", mapping, *hold_low(rtl, netlist, T + "rready", zero)
    yield "target_bready_held_low", mapping, *hold_low(rtl, netlist, T + "bready", zero)
    yield "src_rid_from_bid", mapping, *set_driver(rtl, netlist, S + "rid", d(S + "bid"))
    yield "src_rdata_from_wdata", mapping, *set_driver(rtl, netlist, S + "rdata", d(T + "wdata"))
    yield "tgt_araddr_from_awaddr", mapping, *set_driver(rtl, netlist, T + "araddr",
                                               d(T + "awaddr"))
    yield "tgt_wvalid_port_zero", mapping, *set_driver(rtl, netlist, T + "wvalid", zero)
    yield "tgt_wvalid_internal_zero", mapping, *hold_low(rtl, netlist, T + "wvalid", zero)
    yield "src_rvalid_port_one", mapping, *set_driver(rtl, netlist, S + "rvalid", one)
    yield "src_bvalid_port_one", mapping, *set_driver(rtl, netlist, S + "bvalid", one)
    yield "wdata_reg_reset_value", mapping, *set_reset(rtl, netlist, d(T + "wdata"), 0xDEADBEEF)
    yield "arid_reg_reset_value", mapping, *set_reset(rtl, netlist, d(T + "arid"), 5)
    for ch in ("ar", "aw"):
        r2, n2, inverted = append_not(rtl, netlist, d(T + ch + "valid"))
        yield f"tgt_{ch}valid_inverted", mapping, *set_driver(r2, n2, T + ch + "valid", inverted)
    yield "tgt_rready_port_zero", mapping, *set_driver(rtl, netlist, T + "rready", zero)
    yield "tgt_arvalid_port_one", mapping, *set_driver(rtl, netlist, T + "arvalid", one)
    r2, n2 = set_driver(rtl, netlist, S + "arready", zero)
    yield "src_ready_ports_zero", mapping, *set_driver(r2, n2, S + "awready", zero)
    r2, n2 = hold_low(rtl, netlist, T + "arvalid", zero)
    r2, n2 = hold_low(r2, n2, T + "awvalid", zero)
    r2, n2 = set_driver(r2, n2, S + "arready", zero)
    yield "dead_design", mapping, *set_driver(r2, n2, S + "awready", zero)
    yield "tgt_awaddr_from_araddr", mapping, *set_driver(rtl, netlist, T + "awaddr",
                                               d(T + "araddr"))
    yield "tgt_arlen_from_awlen", mapping, *set_driver(rtl, netlist, T + "arlen", d(T + "awlen"))
    yield "tgt_arcache_from_awcache", mapping, *set_driver(rtl, netlist, T + "arcache",
                                                           d(T + "awcache"))
    yield "tgt_arprot_from_awprot", mapping, *set_driver(rtl, netlist, T + "arprot",
                                               d(T + "awprot"))
    yield "tgt_awid_from_arid", mapping, *set_driver(rtl, netlist, T + "awid", d(T + "arid"))
    r2, n2, cache = rtl, netlist, d(T + "arcache")
    while width_of(n2, cache) < width_of(netlist, d(T + "wstrb")):
        r2, n2, cache = append_concat(r2, n2, cache, d(T + "arcache"))
    yield "tgt_wstrb_from_arcache", mapping, *set_driver(r2, n2, T + "wstrb", cache)
    yield "tgt_wlast_zero", mapping, *set_driver(rtl, netlist, T + "wlast", zero)
    yield "src_bid_from_rid", mapping, *set_driver(rtl, netlist, S + "bid", d(S + "rid"))
    yield "src_bresp_from_rresp", mapping, *set_driver(rtl, netlist, S + "bresp", d(S + "rresp"))
    yield "src_rresp_zero", mapping, *set_driver(rtl, netlist, S + "rresp", const(2, 0))
    yield "src_rlast_zero", mapping, *set_driver(rtl, netlist, S + "rlast", zero)
    yield "src_wready_port_zero", mapping, *set_driver(rtl, netlist, S + "wready", zero)
    yield "tgt_bready_port_zero", mapping, *set_driver(rtl, netlist, T + "bready", zero)
    m = copy.deepcopy(mapping)
    m["context_count"], m["transactions"]["write_count"] = write, read
    yield "map_contexts_swapped", m, rtl, netlist
    m = copy.deepcopy(mapping)
    m["boundaries"]["req/entry"], m["boundaries"]["rsp/entry"] = (
        dict(m["boundaries"]["rsp/entry"]), dict(m["boundaries"]["req/entry"]))
    m["boundaries"]["req/entry"]["write"] = m["boundaries"]["req/entry"].pop("source")
    m["boundaries"]["rsp/entry"]["source"] = m["boundaries"]["rsp/entry"].pop("write")
    yield "map_request_response_swapped", m, rtl, netlist


def rows(netlist):
    return netlist.splitlines()


def values(netlist):
    return [l.split() for l in rows(netlist) if l.startswith("value ")]


def decl(width, idx, reg=False):
    kind = "reg" if reg else "wire"
    if width == 1:
        return f"{kind} nl_internal_v{idx};\n"
    return f"{kind} [{width - 1}:0] nl_internal_v{idx};\n"


def last_decl_end(rtl, idx):
    m = re.search(rf"^(wire|reg)( \[\d+:0\])? nl_internal_v{idx};\n", rtl, re.M)
    if not m:
        raise RuntimeError(f"no declaration of {idx}")
    return m.end()


def append_value(rtl, netlist, width, ops, expr):
    """Append a combinational value. `ops` is the netlist op text, `expr` the
    Verilog right-hand side. Returns texts and the new index."""
    vals = values(netlist)
    new = len(vals)
    r = rows(netlist)
    k = max(i for i, l in enumerate(r) if l.startswith("value "))
    r.insert(k + 1, f"value {width} {ops}")
    at = last_decl_end(rtl, new - 1)
    rtl = rtl[:at] + decl(width, new) + rtl[at:]
    m = re.search(r"^assign nl_[it]_", rtl, re.M)
    rtl = rtl[:m.start()] + f"assign nl_internal_v{new} = {expr};\n" + rtl[m.start():]
    return rtl, "\n".join(r) + "\n", new


def append_const(rtl, netlist, width, lit):
    return append_value(rtl, netlist, width, f"constant {lit}", f"{width}'d{lit}")


def find_const(netlist, width, lit):
    for i, v in enumerate(values(netlist)):
        if v[1:] == [str(width), "constant", str(lit)]:
            return i
    return None


def const(rtl, netlist, width, lit):
    i = find_const(netlist, width, lit)
    if i is not None:
        return rtl, netlist, i
    return append_const(rtl, netlist, width, lit)


def width_of(netlist, i):
    return int(values(netlist)[i][1])


def append_slice(rtl, netlist, a, off, width):
    rtl, netlist, c = const(rtl, netlist, 32, off)
    return append_value(rtl, netlist, width, f"slice {a} {c}",
                        f"nl_internal_v{a}[{off + width - 1}:{off}]")


def append_concat(rtl, netlist, a, b):
    w = width_of(netlist, a) + width_of(netlist, b)
    return append_value(rtl, netlist, w, f"concat {a} {b}",
                        f"{{nl_internal_v{a}, nl_internal_v{b}}}")


def append_not(rtl, netlist, a):
    return append_value(rtl, netlist, width_of(netlist, a), f"bit_not {a}", f"(~nl_internal_v{a})")


def append_state(rtl, netlist, width, nxt, init, clock, reset):
    vals = values(netlist)
    new = len(vals)
    r = rows(netlist)
    nstates = sum(1 for l in r if l.startswith("state "))
    k = max(i for i, l in enumerate(r) if l.startswith("value "))
    r.insert(k + 1, f"value {width} state {nstates}")
    ks = max(i for i, l in enumerate(r) if l.startswith("state "))
    r.insert(ks + 1, f"state {new} {nxt} {clock} {reset} {init}")
    at = last_decl_end(rtl, new - 1)
    rtl = rtl[:at] + decl(width, new, reg=True) + rtl[at:]
    m = rtl.index("  end else begin\n")
    rtl = rtl[:m] + f"    nl_internal_v{new} <= {width}'d{init};\n" + rtl[m:]
    m = rtl.rindex("  end\nend\nendmodule")
    rtl = rtl[:m] + f"    nl_internal_v{new} <= nl_internal_v{nxt};\n" + rtl[m:]
    return rtl, "\n".join(r) + "\n", new


def set_value_line(rtl, netlist, idx, width, ops, expr):
    """Replace value `idx` in both texts."""
    r = rows(netlist)
    pos = [i for i, l in enumerate(r) if l.startswith("value ")][idx]
    r[pos] = f"value {width} {ops}"
    m = re.search(rf"^assign nl_internal_v{idx} = .*\n", rtl, re.M)
    if not m:
        raise RuntimeError(f"no assign for {idx}")
    rtl = rtl[:m.start()] + f"assign nl_internal_v{idx} = {expr};\n" + rtl[m.end():]
    return rtl, "\n".join(r) + "\n"


def state_to(rtl, netlist, idx, k, nxt, init, clock, reset):
    """Turn constant value `idx` into a register (state `k`, next `nxt`)."""
    r = rows(netlist)
    pos = [i for i, l in enumerate(r) if l.startswith("value ")][idx]
    w = int(r[pos].split()[1])
    r[pos] = f"value {w} state {k}"
    ks = max(i for i, l in enumerate(r) if l.startswith("state "))
    r.insert(ks + 1, f"state {idx} {nxt} {clock} {reset} {init}")
    m = re.search(rf"^assign nl_internal_v{idx} = .*\n", rtl, re.M)
    rtl = rtl[:m.start()] + rtl[m.end():]
    rtl = re.sub(rf"^wire( \[\d+:0\])? nl_internal_v{idx};$",
                 lambda mm: f"reg{mm.group(1) or ''} nl_internal_v{idx};",
                 rtl, count=1, flags=re.M)
    m = rtl.index("  end else begin\n")
    rtl = rtl[:m] + f"    nl_internal_v{idx} <= {w}'d{init};\n" + rtl[m:]
    m = rtl.rindex("  end\nend\nendmodule")
    rtl = rtl[:m] + f"    nl_internal_v{idx} <= nl_internal_v{nxt};\n" + rtl[m:]
    return rtl, "\n".join(r) + "\n"


def second_mutants(mapping, rtl, netlist):
    """Faults of buffers, decode, data lanes, response codes and IDs."""
    S, T = f"nl_i_{mapping['initiator']}_", f"nl_t_{mapping['target']}_"
    d = lambda name: driver_of(netlist, name)
    inp = {}
    ports = [l.split() for l in rows(netlist) if l.startswith("port ")]
    for i, v in enumerate(values(netlist)):
        if v[2] == "input":
            inp[ports[int(v[3])][3]] = i
    zero32 = find_const(netlist, 32, 0)

    # A. address bits above 16 cut before decode (source araddr masked)
    a = inp[S + "araddr"]
    user = next(i for i, v in enumerate(values(netlist)) if v[2] == "bit_or" and v[3] == str(a))
    c0 = int(values(netlist)[user][4])
    r2, n2 = set_value_line(rtl, netlist, c0, 32, "constant 65535", "32'd65535")
    yield "addr_cut16_ar", mapping, *set_value_line(r2, n2, user, 32, f"bit_and {a} {c0}",
                                          f"(nl_internal_v{a} & nl_internal_v{c0})")
    # B. source ready ports held 1 (requests taken while busy are lost)
    yield ("src_arready_port_one", mapping,
           *set_driver(rtl, netlist, S + "arready", find_const(netlist, 1, 1)))
    yield ("src_awready_port_one", mapping,
           *set_driver(rtl, netlist, S + "awready", find_const(netlist, 1, 1)))
    yield ("src_wready_port_one", mapping,
           *set_driver(rtl, netlist, S + "wready", find_const(netlist, 1, 1)))
    # C. stuck-at in the AR skid buffer: its address register never loads
    skid = next(i for i, v in enumerate(values(netlist)) if v[2] == "select" and v[5] == str(user))
    buf = int(values(netlist)[skid][4])
    yield "skid_araddr_stuck0", mapping, *set_next(rtl, netlist, buf, zero32)
    # D. byte lane swap within a beat at the target W
    wd = d(T + "wdata")
    r2, n2, sw = append_slice(rtl, netlist, wd, 0, 8)
    for i in range(1, width_of(netlist, wd) // 8):  # Place byte zero in the most significant position.
        r2, n2, lane = append_slice(r2, n2, wd, 8 * i, 8)
        r2, n2, sw = append_concat(r2, n2, sw, lane)
    yield "tgt_wdata_byte_reversed", mapping, *set_driver(r2, n2, T + "wdata", sw)
    # E. strobe inversion at the target W
    r2, n2, inv = append_not(rtl, netlist, d(T + "wstrb"))
    yield "tgt_wstrb_inverted", mapping, *set_driver(r2, n2, T + "wstrb", inv)
    # F. response code mapping: swap the two bits of RRESP and BRESP at the source
    for ch in ("rresp", "bresp"):
        x = d(S + ch)
        r2, n2, b0 = append_slice(rtl, netlist, x, 0, 1)
        r2, n2, b1 = append_slice(r2, n2, x, 1, 1)
        r2, n2, sw = append_concat(r2, n2, b0, b1)
        yield f"src_{ch}_bits_swapped", mapping, *set_driver(r2, n2, S + ch, sw)
    # G. ID truncation: keep only bit 0
    x = d(T + "arid")
    r2, n2, b0 = append_slice(rtl, netlist, x, 0, 1)
    r2, n2, z3 = const(r2, n2, 3, 0)
    r2, n2, t = append_concat(r2, n2, z3, b0)
    yield "tgt_arid_bit0_only", mapping, *set_driver(r2, n2, T + "arid", t)
    x = d(S + "rid")
    r2, n2, b0 = append_slice(rtl, netlist, x, 0, 1)
    r2, n2, z1 = const(r2, n2, 1, 0)
    r2, n2, t = append_concat(r2, n2, z1, b0)
    yield "src_rid_bit0_only", mapping, *set_driver(r2, n2, S + "rid", t)
    # H. cache mapping dropped: target ARCACHE is the raw latched source value
    raw = None
    stack = [d(T + "arcache")]
    while stack:
        i = stack.pop()
        v = values(netlist)[i]
        if v[2] == "state" and v[1] == "4":
            raw = i
            break
        if v[2] not in ("input", "constant", "state"):
            stack.extend(int(x) for x in v[3:])
    yield "tgt_arcache_unmapped", mapping, *set_driver(rtl, netlist, T + "arcache", raw)
    # I. faults hidden by the request premises
    yield ("tgt_arsize_from_awsize", mapping,
           *set_driver(rtl, netlist, T + "arsize", d(T + "awsize")))
    yield ("tgt_arburst_from_awburst", mapping,
           *set_driver(rtl, netlist, T + "arburst", d(T + "awburst")))
    yield ("tgt_arlen_const_0", mapping,
           *set_driver(rtl, netlist, T + "arlen", find_const(netlist, 8, 0)))
    # J. acceptance delayed by two edges: AR ready needs arvalid seen on the two edges before
    rdy = d(S + "arready")
    v = values(netlist)[rdy]
    if v[2] != "bit_or":
        raise RuntimeError("arready is not an OR")
    k_const = int(v[4])
    nstates = sum(1 for l in rows(netlist) if l.startswith("state "))
    r2, n2, d1 = append_state(rtl, netlist, 1, inp[S + "arvalid"], 0, mapping["clock"],
                              mapping["reset"])
    r2, n2 = state_to(r2, n2, k_const, nstates + 1, d1, 0, mapping["clock"], mapping["reset"])
    r2, n2 = set_value_line(r2, n2, rdy, 1, f"bit_and {v[3]} {k_const}",
                            f"(nl_internal_v{v[3]} & nl_internal_v{k_const})")
    # the circuit's own handshake uses the delayed ready as well
    base = int(v[3])
    for i, u in enumerate(values(n2)):
        if i != rdy and u[2] == "bit_and" and u[4] == str(base):
            r2, n2 = set_value_line(r2, n2, i, int(u[1]), f"bit_and {u[3]} {rdy}",
                                    f"(nl_internal_v{u[3]} & nl_internal_v{rdy})")
    yield "accept_delayed_2", mapping, r2, n2


def expect(netlist, idx, text):
    """Fail when value `idx` is not the line a mutant was written for."""
    got = " ".join(values(netlist)[idx][1:])
    if got != text:
        raise RuntimeError(f"value {idx} is '{got}', expected '{text}'")


def gate(rtl, netlist, op, a, b, width=1):
    sym = {"bit_and": "&", "bit_or": "|"}[op]
    return append_value(rtl, netlist, width, f"{op} {a} {b}",
                        f"(nl_internal_v{a} {sym} nl_internal_v{b})")


def select(rtl, netlist, c, a, b):
    return append_value(rtl, netlist, width_of(netlist, a), f"select {c} {a} {b}",
                        f"(nl_internal_v{c} ? nl_internal_v{a} : nl_internal_v{b})")


def toggle_from(rtl, netlist, k, clock, reset):
    """Turn the one-bit constant 0 at `k` into a register that flips on every edge."""
    states = sum(1 for line in rows(netlist) if line.startswith("state "))
    rtl, netlist, nk = append_not(rtl, netlist, k)
    return state_to(rtl, netlist, k, states, nk, 0, clock, reset)


# Values of the generated fixtures that the port faults rewrite, by data width:
# the line each one has and its index. The two widths share the lower part of
# the netlist and differ above it.
FIXTURE = {
    32: {
        "rdata_decerr": (32, "32 state 9"),
        "bresp_decerr": (1982, "2 concat 34 1897"),
        "b_ready": (1822, "1 bit_and 1814 1821"),
        "skid_arid": (1478, "2 state 120"),
        "skid_awid": (1792, "2 state 130"),
        "wbuf_data": (1828, "32 state 133"),
        "wbuf_strb": (1829, "4 state 134"),
        "wbuf_out": (3870, "32 select 6 1828 3869"),
        "tgt_arid": (5120, "2 select 5119 2379 1478"),
        "awid_held": (3783, "2 bit_or 3781 3782"),
    },
    64: {
        "rdata_decerr": (32, "64 state 9"),
        "bresp_decerr": (2012, "2 concat 34 1927"),
        "b_ready": (1852, "1 bit_and 1844 1851"),
        "skid_arid": (1496, "2 state 120"),
        "skid_awid": (1822, "2 state 130"),
        "wbuf_data": (1858, "64 state 133"),
        "wbuf_strb": (1859, "8 state 134"),
        "wbuf_out": (4131, "64 select 6 1858 4130"),
        "tgt_arid": (5519, "2 select 5518 2542 1496"),
        "awid_held": (4018, "2 bit_or 4016 4017"),
    },
}
# Values both widths share.
SHARED = {"rid_decerr": (62, "2 state 16"),
          "rresp_decerr": (40, "2 concat 34 39"), "window_mask": (519, "32 constant 16"),
          "window_high": (520, "16 slice 293 519"), "window_zero": (521, "16 constant 0"),
          "aw_window": (836, "1 equal 834 835"), "aw_inside": (566, "1 equal 564 565"),
          "ar_inside": (522, "1 equal 520 521"), "one": (34, "1 constant 1"),
          "skid_awaddr": (603, "32 state 94"), "wbuf_full": (6, "1 state 1"),
          "skid_ar_out": (293, "32 select 15 289 292"), "rid_sel": (27, "1 bit_and 23 26"),
          "rid_held": (61, "2 state 15"), "ar_gate": (18, "1 constant 0"),
          "ar_ready": (19, "1 bit_or 17 18"), "ar_take": (258, "1 bit_or 256 257"),
          "w_gate": (4, "1 constant 0"), "w_ready": (5, "1 bit_or 3 4"),
          "w_take": (847, "1 bit_or 845 846"), "r_take": (206, "1 bit_and 204 205")}


def third_mutants(mapping, rtl, netlist):
    """Faults affecting the local DECERR path, buffers while reads and
    writes overlap, W before AW, IDs, acceptance speed, the AXI rule that a
    stalled valid holds its payload, and faults that the premises hide."""
    S, T = f"nl_i_{mapping['initiator']}_", f"nl_t_{mapping['target']}_"
    clock, reset = mapping["clock"], mapping["reset"]
    d = lambda name: driver_of(netlist, name)
    ports = [l.split() for l in rows(netlist) if l.startswith("port ")]
    inp = {ports[int(v[3])][3]: i for i, v in enumerate(values(netlist)) if v[2] == "input"}
    width = width_of(netlist, d(S + "rdata"))
    at = dict(SHARED, **FIXTURE[width])
    for idx, text in at.values():
        expect(netlist, idx, text)
    ix = {key: idx for key, (idx, _) in at.items()}
    zero1, one1 = find_const(netlist, 1, 0), find_const(netlist, 1, 1)

    def rewrite(key, ops, expr, r=rtl, n=netlist):
        idx = ix[key]
        return set_value_line(r, n, idx, width_of(n, idx), ops, expr)

    def stuck(key, r=rtl, n=netlist):
        r, n, z = const(r, n, width_of(n, ix[key]), 0)
        return set_next(r, n, ix[key], z)

    # A. local DECERR answers and the window decode
    yield "decerr_rid_stale", mapping, *set_driver(rtl, netlist, S + "rid", ix["rid_decerr"])
    yield "decerr_rdata_stale", mapping, *set_driver(rtl, netlist, S + "rdata", ix["rdata_decerr"])
    yield "decerr_rresp_slverr", mapping, *rewrite("rresp_decerr", "constant 2", "2'd2")
    yield "decerr_bresp_slverr", mapping, *rewrite("bresp_decerr", "constant 2", "2'd2")
    r2, n2 = rewrite("window_mask", "constant 17", "32'd17")
    r2, n2 = set_value_line(r2, n2, ix["window_high"], 15, "slice 293 519",
                            "nl_internal_v293[31:17]")
    r2, n2 = set_value_line(r2, n2, ix["window_zero"], 15, "constant 0", "15'd0")
    for idx in (ix["window_high"], ix["window_zero"]):
        r2 = r2.replace(f"wire [15:0] nl_internal_v{idx};\n",
                        f"wire [14:0] nl_internal_v{idx};\n", 1)
    yield "window_ar_17", mapping, r2, n2
    yield "window_aw_from_ar", mapping, *rewrite(
        "aw_window", f"bit_and {ix['ar_inside']} {ix['one']}",
        f"(nl_internal_v{ix['ar_inside']} & nl_internal_v{ix['one']})")
    b_ready = values(netlist)[ix["b_ready"]]
    yield "decerr_b_without_w", mapping, *rewrite(
        "b_ready", f"bit_and {b_ready[3]} {ix['aw_inside']}",
        f"(nl_internal_v{b_ready[3]} & nl_internal_v{ix['aw_inside']})")
    # B. buffers while reads and writes overlap, W before AW, order and IDs
    for name, key in (("skid_arid_stuck0", "skid_arid"), ("skid_awaddr_stuck0", "skid_awaddr"),
                      ("skid_awid_stuck0", "skid_awid"), ("wbuf_data_stuck0", "wbuf_data"),
                      ("wbuf_strb_stuck0", "wbuf_strb")):
        yield name, mapping, *stuck(key)
    yield "wbuf_flag_never_set", mapping, *set_next(rtl, netlist, ix["wbuf_full"], zero1)
    out = values(netlist)[ix["skid_ar_out"]]
    yield "skid_ar_order_swapped", mapping, *rewrite(
        "skid_ar_out", f"select {out[3]} {out[5]} {out[4]}",
        f"(nl_internal_v{out[3]} ? nl_internal_v{out[5]} : nl_internal_v{out[4]})")
    yield "src_rid_from_arid_input", mapping, *set_driver(rtl, netlist, S + "rid", inp[S + "arid"])
    out = values(netlist)[ix["wbuf_out"]]
    yield "wbuf_order_swapped", mapping, *rewrite(
        "wbuf_out", f"select {out[3]} {out[5]} {out[4]}",
        f"(nl_internal_v{out[3]} ? nl_internal_v{out[5]} : nl_internal_v{out[4]})")
    out = values(netlist)[ix["tgt_arid"]]
    yield "skid_arid_from_awid", mapping, *rewrite(
        "tgt_arid", f"select {out[3]} {ix['awid_held']} {out[5]}",
        f"(nl_internal_v{out[3]} ? nl_internal_v{ix['awid_held']} : nl_internal_v{out[5]})")
    # C. source ready gated by a register that flips on every edge
    for name, port in (("accept_toggle_ar", "arready"), ("accept_toggle_aw", "awready"),
                       ("accept_toggle_w", "wready")):
        rdy = d(S + port)
        v = values(netlist)[rdy]
        base, k = int(v[3]), int(v[4])
        if v[2] != "bit_or" or values(netlist)[k][2:] != ["constant", "0"]:
            raise RuntimeError(f"{port} is not base | 0: {v}")
        r2, n2 = toggle_from(rtl, netlist, k, clock, reset)
        r2, n2 = set_value_line(r2, n2, rdy, 1, f"bit_and {base} {k}",
                                f"(nl_internal_v{base} & nl_internal_v{k})")
        users = 0
        for i, u in enumerate(values(n2)):
            if i > rdy and u[2] == "bit_and" and str(base) in u[3:5]:
                x, y = (str(rdy) if z == str(base) else z for z in u[3:5])
                r2, n2 = set_value_line(r2, n2, i, int(u[1]), f"bit_and {x} {y}",
                                        f"(nl_internal_v{x} & nl_internal_v{y})")
                users += 1
        if not users:
            raise RuntimeError(f"{port}: no internal users rewired")
        yield name, mapping, r2, n2
    # The design sees a valid only on the edges where its own ready is offered.
    for name, gate_key, ready_key, ready_ops, take_key, kept in (
            ("accept_slow_ar", "ar_gate", "ar_ready", "bit_and", "ar_take", 3),
            ("accept_slow_w", "w_gate", "w_ready", "bit_and", "w_take", 3),
            ("answer_slow_r", "ar_gate", "ar_ready", "bit_or", "r_take", 4)):
        k = ix[gate_key]
        r2, n2 = toggle_from(rtl, netlist, k, clock, reset)
        base = values(netlist)[ix[ready_key]][3]
        other = base if ready_ops == "bit_or" else k
        sym = "|" if ready_ops == "bit_or" else "&"
        r2, n2 = set_value_line(r2, n2, ix[ready_key], 1, f"{ready_ops} {base} {other}",
                                f"(nl_internal_v{base} {sym} nl_internal_v{other})")
        take = values(netlist)[ix[take_key]]
        r2, n2 = set_value_line(r2, n2, ix[take_key], 1, f"bit_and {take[kept]} {k}",
                                f"(nl_internal_v{take[kept]} & nl_internal_v{k})")
        yield name, mapping, r2, n2
    # D. a stalled valid must keep its payload and stay high
    for name, port, ready in (("tgt_araddr_unstable", T + "araddr", T + "arready"),
                              ("src_rdata_unstable", S + "rdata", S + "rready")):
        x = d(port)
        r2, n2, nx = append_not(rtl, netlist, x)
        r2, n2, s2 = select(r2, n2, inp[ready], x, nx)
        yield name, mapping, *set_driver(r2, n2, port, s2)
    v = d(T + "arvalid")
    zero = find_const(netlist, 1, 0)
    r2, n2, tg = append_state(rtl, netlist, 1, zero, 0, clock, reset)
    r2, n2, ntg = append_not(r2, n2, tg)
    r2, n2 = set_next(r2, n2, tg, ntg)
    r2, n2, o = gate(r2, n2, "bit_or", inp[T + "arready"], tg)
    r2, n2, x = gate(r2, n2, "bit_and", v, o)
    yield "tgt_arvalid_flicker", mapping, *set_driver(r2, n2, T + "arvalid", x)
    # E. faults the premises hide (aligned full-width single beats, waits of
    # at most two edges) and an ID fault they do not hide
    addr = d(T + "araddr")
    aw = width_of(netlist, addr)
    r2, n2, mask = append_const(rtl, netlist, aw, (1 << aw) - 4)
    r2, n2, x = gate(r2, n2, "bit_and", addr, mask, aw)
    yield "tgt_araddr_low2_zero", mapping, *set_driver(r2, n2, T + "araddr", x)
    r2, n2, full = const(rtl, netlist, 3, (width // 8).bit_length() - 1)
    yield "tgt_arsize_const_full", mapping, *set_driver(r2, n2, T + "arsize", full)
    yield "tgt_wlast_const_1", mapping, *set_driver(rtl, netlist, T + "wlast", one1)
    r2, n2, low = append_slice(rtl, netlist, inp[T + "rid"], 0, 2)
    r2, n2, x = append_value(r2, n2, 2, f"select {ix['rid_sel']} {ix['rid_held']} {low}",
                             f"(nl_internal_v{ix['rid_sel']} ? nl_internal_v{ix['rid_held']} : "
                             f"nl_internal_v{low})")
    yield "src_rid_from_tgt_rid", mapping, *set_driver(r2, n2, S + "rid", x)
    r2, n2, nr = append_not(rtl, netlist, inp[T + "arready"])
    r2, n2, st = gate(r2, n2, "bit_and", v, nr)
    r2, n2, s1 = append_state(r2, n2, 1, st, 0, clock, reset)
    r2, n2, s2 = append_state(r2, n2, 1, s1, 0, clock, reset)
    r2, n2, s3 = append_state(r2, n2, 1, s2, 0, clock, reset)
    r2, n2, c12 = gate(r2, n2, "bit_and", s1, s2)
    r2, n2, c123 = gate(r2, n2, "bit_and", c12, s3)
    r2, n2, x = select(r2, n2, c123, inp[S + "araddr"], addr)
    yield "tgt_araddr_corrupt_after_3_stalls", mapping, *set_driver(r2, n2, T + "araddr", x)


def mutants(mapping, rtl, netlist):
    yield from first_mutants(mapping, rtl, netlist)
    yield from second_mutants(mapping, rtl, netlist)
    yield from third_mutants(mapping, rtl, netlist)
