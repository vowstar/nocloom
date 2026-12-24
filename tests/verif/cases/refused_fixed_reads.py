"""Refused FIXED bursts beside decode errors at a narrower target of each protocol.

A FIXED burst wider than its target gets SLVERR on every beat without access. Decode errors of other
IDs and of a second source arrive at the same time. Each read must keep its own beat count and last
beat, and each write its own response. A wider peer target gives the sources their width cut.
"""

from nlverif import config as nlconfig

PEERS = {
    "axi4": ("axi_slave", dict(id_width=3, len_width=8, attributes="amba"), {}),
    "axi3": ("axi_slave", dict(id_width=3, len_width=4, attributes="amba"), {}),
    "axi4_lite": ("axi_slave", dict(attributes="amba"), dict(lite=True)),
    "apb4": ("apb_slave", dict(attributes="amba"), dict(dialect=4)),
    "ahb_lite": ("ahb_slave", dict(attributes="amba"), {}),
    "wishbone": ("wishbone_slave", dict(address_unit="byte", cycles="classic"), {}),
    "tl_ul": ("tl_slave", {}, {}),
}


def companion(protocol, slots):
    kind, fields, options = PEERS[protocol]
    target = dict(name="t0", clock_domain="main", protocol=protocol, data_width=32,
                  mappings=[dict(base="0x1e00", size="0x200"),
                            dict(base="0x1700", size="0x100")], **fields)
    if protocol == "axi4":
        target["max_outstanding"] = 4
    peer = dict(name="t1", clock_domain="main", protocol="axi4", data_width=256, id_width=3,
                len_width=8, max_outstanding=4, attributes="amba",
                mappings=[dict(base="0x2000", size="0x1000"),
                          dict(base="0x1600", size="0x100")])
    cfg = dict(
        schema_version=10, name="refused_fixed_" + protocol, address_width=16, clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n")],
        initiators=[dict(name=name, clock_domain="main", protocol="axi4", data_width=width,
                         id_width=2, len_width=8, max_outstanding=slots)
                    for name, width in (("s0", 64), ("s1", 128))],
        targets=[target, peer], connectivity="all",
        output=dict(backend="verilog", language="verilog_2001"))
    model = nlconfig.targets(cfg, error_data_zero=True)
    return dict(label=f"{protocol}_{slots}", dut=dict(source="cli", config=cfg),
                bfms=[dict(name="s0", kind="axi_master", endpoint="initiator:s0"),
                      dict(name="s1", kind="axi_master", endpoint="initiator:s1"),
                      dict(name="t0", kind=kind, endpoint="target:t0", salt=7, **options),
                      dict(name="t1", kind="axi_slave", endpoint="target:t1", salt=9)],
                model=dict(routes=nlconfig.routes(cfg), keeps_decerr=True, targets=model))


CASE = dict(name="refused_fixed_reads", contracts=["AXI.WIDTH.ENDPOINT"],
            configs=[companion(protocol, slots) for protocol in PEERS for slots in (2, 4)],
            max_cycles=100000)


def scenario(t, seed):
    t.reset(8)
    t.delay(8)
    for divide in (1, 3):
        for port in ("s0", "s1") if divide > 1 else ():
            t.ready(port, "r", "modulo", divide, 0)
            t.ready(port, "b", "modulo", divide, 1)
        for issue in (t.write, t.read):
            for beats in range(1, 17):
                # The second source hits a hole of the same page while the first is refused.
                issue("s1", 0x1070, size=4, beats=8, burst="incr", id=0)
                issue("s0", 0x1e00, size=2, beats=2, burst="wrap", id=3)
                issue("s0", 0x1e48, size=3, beats=beats, burst="fixed", id=1)
                issue("s1", 0x8000, size=4, beats=beats, burst="incr", id=1)
                issue("s0", 0x9000, size=3, beats=beats, burst="incr", id=3)
                issue("s0", 0x1700 if beats % 2 else 0x2100, size=3, beats=4, burst="incr", id=2)
                issue("s0", 0x1e40, size=3, beats=17 - beats, burst="fixed", id=1)
                t.drain(limit=20000, label="REFUSED")
    t.end()
