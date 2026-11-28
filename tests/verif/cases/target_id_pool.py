"""AXI bursts that share, exhaust and reuse target ID slots."""


def configuration():
    face = dict(clock_domain="main", protocol="axi4", data_width=32, len_width=8)
    return dict(
        schema_version=10, name="id_pool", address_width=32, clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk", reset_port="reset_n")],
        initiators=[dict(face, name="s", id_width=4, max_outstanding=8)],
        targets=[dict(face, name="t", id_width=1, id_policy="pooled", max_outstanding=4,
                      attributes="amba", mappings=[dict(base="0x0", size="0x1000")])],
        connectivity="all", output=dict(backend="verilog", language="verilog_2001"))


CASE = dict(contracts=["AXI.TARGET.R_INTERLEAVE"], config=configuration())
