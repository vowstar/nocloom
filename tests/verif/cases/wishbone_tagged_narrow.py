"""Narrow reads into a 64-bit tagged Wishbone target beside a 32-bit tagged one.

Packets of a long narrow INCR read are cut at 64-bit words when the read starts in the
upper half of a word; each returned word answers its own source beats."""

from nlverif import config as nlconfig


def companion(source, wide="t1", narrow="t0"):
    """A 64-bit target `wide` at 0x1000 and a 32-bit target `narrow` at 0x2000; the names set
    which target the source's packet table lists first."""
    targets = [dict(name=name, clock_domain="main", protocol="wishbone", data_width=bits,
                    address_unit="byte", burst_tags=True,
                    mappings=[dict(base=base, size="0x1000")])
               for name, bits, base in ((wide, 64, "0x1000"), (narrow, 32, "0x2000"))]
    cfg = dict(schema_version=10, name=f"wishbone_tagged_narrow_{source}", address_width=32,
               reset_ports=[dict(name="reset_n")], test_ports=[dict(name="test")],
               clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n",
                                   test_port="test")],
               initiators=[dict(name="s0", clock_domain="main", protocol="axi4",
                                data_width=source, id_width=2, len_width=8)],
               targets=targets, connectivity="all",
               output=dict(backend="verilog", language="verilog_2001"))
    return dict(label=f"source{source}_{wide}", dut=dict(source="cli", config=cfg),
                bfms=[dict(name="s0", kind="axi_master", endpoint="initiator:s0")] +
                     [dict(name=t, kind="wishbone_slave", endpoint="target:" + t, salt=5 + k)
                      for k, t in enumerate((wide, narrow))],
                model=dict(routes=nlconfig.routes(cfg), keeps_decerr=nlconfig.keeps_decerr(cfg),
                           targets=nlconfig.targets(cfg, error_data_zero=True)))


CASE = dict(name="wishbone_tagged_narrow", contracts=["AXI.ROUTE.LOCAL_OFFSET"],
            configs=[companion(bits) for bits in (64, 128, 32)] + [companion(64, "t0", "t1")],
            max_cycles=60000)


def scenario(t, seed):
    t.reset(8)
    t.delay(10)
    n = 0
    for size in (0, 1):
        for low in (0x4, 0xC, 0x2, 0xE, 0x0):
            if low % (1 << size):
                continue
            for base in (0x1300, 0x2300):
                t.read("s0", base + 0x100 * n + low, size=size, beats=64, id=n % 4, cache=3)
                t.drain(limit=6000, label="NARROW_READ")
                t.write("s0", base + 0x100 * n + low, size=size, beats=64, id=n % 4, cache=3)
                t.drain(limit=6000, label="NARROW_WRITE")
            n += 1
    t.end()
