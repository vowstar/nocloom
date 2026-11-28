"""A TL-UL target with one to four contexts sends no message for bytes without strobes."""

from nlverif import config as nlconfig


def no_empty_puts(port):
    """No write reaches the TileLink slave with an all-zero mask."""
    def oracle(checker, events, sources, targets):
        out = [dict(detail="write message without strobes", port=t.port, addr=hex(t.addr))
               for t in targets if t.port == port and t.dir == "w" and t.beats
               and t.beats[0][1] == 0]
        return out[:8]
    return oracle


def companion(contexts):
    cfg = dict(
        schema_version=10, name=f"tilelink_ul_zero_strobes_{contexts}", address_width=16,
        clock_gating=False, reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n")],
        initiators=[dict(name="s", clock_domain="main", protocol="axi4", data_width=32,
                         id_width=2, len_width=4, max_outstanding=4)],
        targets=[dict(name="t", clock_domain="main", protocol="tl_ul", data_width=32,
                      max_outstanding=contexts, source_width=2,
                      mappings=[dict(base="0x0", size="0x1000")])],
        connectivity="all", output=dict(backend="verilog", language="verilog_2001"))
    return dict(label=f"contexts{contexts}", dut=dict(source="cli", config=cfg),
                bfms=[dict(name="s", kind="axi_master", endpoint="initiator:s"),
                      dict(name="t", kind="tl_slave", endpoint="target:t", salt=1)],
                model=dict(routes=nlconfig.routes(cfg),
                           targets=nlconfig.targets(cfg, error_data_zero=True)),
                oracle=no_empty_puts("t"))


CASE = dict(name="tilelink_ul_zero_strobes", contracts=["AXI.W.UNSTROBED_ZERO", "TL.ACCESS"],
            configs=[companion(k) for k in (2, 3, 4, 1)], max_cycles=40000)


def scenario(t, seed):
    t.reset(16)
    t.delay(8)
    t.set("t", "wait", 2)
    # Narrow beats without strobes next to strobed ones in the same word, then a full word with
    # strobes only at its ends; each block is read back.
    tables = ([0x0, 0xF], [0xF, 0x0], [0x0, 0x0, 0xF, 0x0], [0x9], [0x6, 0x0])
    base = 0x40
    for size in (0, 1, 2):
        for offset in range(0, 4, 1 << size):
            for masks in tables:
                t.strobes("s", masks, lanes=4)
                t.write("s", base + offset, size=size, beats=4, id=1, strobe="table", salt=base)
                t.drain(limit=3000, label="ZERO_STROBE_WRITE")
                t.read("s", base, beats=4, id=2)
                t.drain(limit=3000, label="ZERO_STROBE_READ")
                base += 0x10
    t.end()
