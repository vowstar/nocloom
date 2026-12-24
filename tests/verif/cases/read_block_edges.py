"""Reads across mapping edges of one 4 KiB page at a target with a read interleave block.

A read leaves the source port pipe once: with its first packet when that one goes to a target with
a block, else with its last. The first packet decides for the whole read, also when a later one
goes to a hole or to a target without a block. Reads of other IDs follow at once, so a read that
stays in the pipe blocks them and one that leaves it twice loses them.
"""

from nlverif import config as nlconfig


def companion(name, width, target, words, windows, slots, other=None, address_width=32,
              inside=None):
    """One initiator, a target t0 with blocks of `words` and an optional t1 without one."""
    def outlet(k, window):
        base, size = window
        burst = {} if slots is None else dict(max_outstanding=slots)
        block = dict(read_block_words=words) if words and not k else {}
        return dict(name=f"t{k}", clock_domain="main", protocol="axi4", data_width=target,
                    id_width=4, len_width=8, attributes="amba", **burst, **block,
                    mappings=[dict(base=hex(base), size=hex(size), local_address=hex(base))])

    targets = [outlet(0, windows)] + ([outlet(1, other)] if other else [])
    source = dict(name="s0", clock_domain="main", protocol="axi4", data_width=width, id_width=2,
                  len_width=8, **({} if slots is None else dict(max_outstanding=slots)))
    cfg = dict(
        schema_version=10, name="block_edges_" + name, address_width=address_width,
        clock_gating=False, reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n")],
        initiators=[source], targets=targets, connectivity="all",
        output=dict(backend="verilog", language="verilog_2001"))
    edges = sorted({e for b, n in [windows] + ([other] if other else []) for e in (b, b + n)
                    if e % 0x1000})
    return dict(label=name, dut=dict(source="cli", config=cfg),
                bfms=[dict(name="s0", kind="axi_master", endpoint="initiator:s0")] +
                     [dict(name=t["name"], kind="axi_slave", endpoint="target:" + t["name"],
                           salt=7 + 4 * k) for k, t in enumerate(targets)],
                model=dict(routes=nlconfig.routes(cfg), keeps_decerr=True,
                           targets=nlconfig.targets(cfg)),
                scenario_args=dict(bits=width, words=words, edges=edges,
                                   inside=windows[0] if inside is None else inside))


HALF = (0x1400, 0x400)
CASE = dict(name="read_block_edges",
            contracts=["AXI.TARGET.R_INTERLEAVE", "AXI.ROUTE.LOCAL_OFFSET"],
            configs=[companion("half", 64, 64, 2, HALF, 4),
                     companion("one_burst", 64, 64, 2, HALF, None),
                     companion("four_words", 64, 64, 4, HALF, 4),
                     companion("narrow_target", 64, 32, 4, HALF, 4),
                     companion("wide_target", 32, 64, 2, HALF, 4),
                     companion("neighbour", 64, 64, 4, HALF, 4, other=(0x1800, 0x200)),
                     companion("neighbour_narrow", 64, 32, 8, HALF, 4, other=(0x1800, 0x200)),
                     companion("nested_full_space", 64, 64, 2, (0x0, 0x10000), 4,
                               other=HALF, address_width=16, inside=0x1000)],
            max_cycles=200000)


def scenario(t, seed, bits=64, words=2, edges=(), inside=0x1400):
    t.set("t0", "r_ilv", words)
    t.set("t0", "r_lat", 2)
    t.reset(8)
    t.delay(8)
    top = (bits // 8).bit_length() - 1
    sent = 0
    for stalls in (False, True):
        if stalls:
            t.ready("s0", "r", "modulo", 3, 0)
        for edge in edges:
            for size in range(top + 1):
                for beats in (2, 5, 16):
                    for before in sorted({1, beats // 2, beats - 1}):
                        t.read("s0", edge - (before << size), size=size, beats=beats,
                               burst="incr", id=sent % 4, cache=2)
                        # A read of another ID behind it, inside the first target's window.
                        t.read("s0", inside + 0x100 + sent * 32 % 0x200, size=top, beats=3,
                               burst="incr", id=(sent + 1) % 4, cache=2)
                        sent += 1
                        if sent % 3 == 0:
                            t.drain(limit=5000, label="BLOCK")
        t.drain(limit=5000, label="BLOCK")
    t.end()
