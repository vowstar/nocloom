"""Narrow bursts that run from a wide target into a narrower target of the same 4 KiB page.

The packets of such a burst go to targets of different data widths. Each one must fit its own
target port. The shared checker compares every byte and rejects a request wider than its port.
Bursts start on both sides of each edge, and WRAP bursts have containers across the edges.
"""

from nlverif import config as nlconfig

PEERS = {
    "axi4": ("axi_slave",
             dict(id_width=3, len_width=8, max_outstanding=4, attributes="amba"), {}),
    "apb4": ("apb_slave", dict(attributes="amba"), dict(dialect=4)),
}
# Per layout: the targets as (width, protocol, base, size). A width of None is the initiator's.
LAYOUTS = {
    "adjacent": ((None, "axi4", 0x1000, 0x800), (32, "axi4", 0x1800, 0x800)),
    "gap": ((None, "axi4", 0x1000, 0x400), (32, "axi4", 0x1800, 0x800)),
    "between": ((None, "axi4", 0x1000, 0x400), (32, "axi4", 0x1400, 0x20),
                (64, "axi4", 0x1420, 0x20)),
    "nested": ((None, "axi4", 0x0, 0x4000), (32, "axi4", 0x1400, 0x40)),
    "narrow_holder": ((32, "axi4", 0x0, 0x4000), (None, "axi4", 0x1400, 0x40)),
    "apb": ((None, "axi4", 0x1000, 0x800), (32, "apb4", 0x1800, 0x800)),
}


def network(bits, layout, write, slots=2):
    label = f"{bits}_{layout}_{slots}_{'write' if write else 'read'}"
    targets, bfms = [], [dict(name="s0", kind="axi_master", endpoint="initiator:s0")]
    for k, (width, protocol, base, size) in enumerate(LAYOUTS[layout]):
        kind, fields, options = PEERS[protocol]
        targets.append(dict(name=f"t{k}", clock_domain="main", protocol=protocol,
                            data_width=width or bits,
                            mappings=[dict(base=hex(base), size=hex(size),
                                           local_address=hex(base))], **fields))
        bfms.append(dict(name=f"t{k}", kind=kind, endpoint=f"target:t{k}", salt=7 + 4 * k,
                         **options))
    cfg = dict(
        schema_version=10, name="packet_window_" + layout, address_width=16, clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n")],
        initiators=[dict(name="s0", clock_domain="main", protocol="axi4", data_width=bits,
                         id_width=2, len_width=8, max_outstanding=slots)],
        targets=targets, connectivity="all",
        output=dict(backend="verilog", language="verilog_2001"))
    edges = sorted({edge for _, _, base, size in LAYOUTS[layout] for edge in (base, base + size)
                    if edge % 0x1000})
    return dict(label=label, dut=dict(source="cli", config=cfg), bfms=bfms,
                model=dict(routes=nlconfig.routes(cfg), keeps_decerr=True,
                           targets=nlconfig.targets(cfg, error_data_zero=True)),
                scenario_args=dict(bits=bits, edges=edges, write=write))


CASE = dict(name="packet_window_width", contracts=["AXI.ROUTE.LOCAL_OFFSET", "AXI.WIDTH.ENDPOINT"],
            configs=[network(bits, layout, write) for bits in (64, 128) for layout in LAYOUTS
                     for write in (False, True)] +
                    [network(128, "between", write, slots) for slots in (1, 4)
                     for write in (False, True)],
            max_cycles=400000)


def scenario(t, seed, bits=64, edges=(), write=False):
    t.reset(8)
    t.delay(8)
    issue = t.write if write else t.read
    sent = 0
    for stall in (False, True):
        if stall:
            t.ready("s0", "b" if write else "r", "modulo", 3, 0)
        for edge in edges:
            for size in range((bits // 8).bit_length()):
                for beats in (2, 7, 16):
                    for before in sorted({1, beats // 2, beats - 1}):
                        issue("s0", edge - (before << size), size=size, beats=beats, burst="incr",
                              id=sent % 4, cache=2)
                        sent += 1
                for beats in (4, 16):
                    # The container that holds the last beat below the edge, from three starts.
                    base = (edge - (1 << size)) & ~((beats << size) - 1)
                    for start in (0, 1, beats - 1):
                        issue("s0", base + (start << size), size=size, beats=beats, burst="wrap",
                              id=sent % 4, cache=2)
                        sent += 1
                t.drain(limit=20000, label="EDGE")
    t.end()
