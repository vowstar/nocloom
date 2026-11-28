"""Ordered Wishbone terminations from a full target and from a timed-out target."""


def configuration(capacity, width=32, word=False):
    face = dict(clock_domain="main", protocol="wishbone", data_width=width,
                address_unit="word" if word else "byte", cycles="pipelined")
    return dict(
        schema_version=10, name="wb_capacity", address_width=32, clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk", reset_port="reset_n")],
        initiators=[dict(face, name="s", max_outstanding=32)],
        targets=[dict(face, name="t", retry="error", max_outstanding=capacity,
                      timeout=dict(cycles=64, on_expiry="error"),
                      mappings=[dict(base="0x0", size="0x1000")])],
        connectivity="all", output=dict(backend="verilog", language="verilog_2001"))


def blocked_configuration(capacity=8, width=32):
    cfg = configuration(capacity, width)
    cfg["initiators"] = [dict(name="s", protocol="axi4", data_width=width, clock_domain="main",
                              id_width=4, len_width=8, max_outstanding=16)]
    return cfg


CASE = dict(contracts=["WB.PIPELINED.CREDIT"])
