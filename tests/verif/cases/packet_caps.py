"""A pair limit above the target limit leaves the target's AxLEN cap in force."""

from nlverif import config as nlconfig


CONFIG = dict(
    schema_version=10, name="packet_caps", address_width=16, clock_gating=False,
    reset_ports=[dict(name="reset_n")],
    clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n")],
    initiators=[dict(name="s0", clock_domain="main", protocol="axi4", data_width=32,
                     len_width=8, id_width=2)],
    targets=[dict(name="t0", clock_domain="main", protocol="axi4", data_width=32, len_width=4,
                  attributes="amba",
                  mappings=[dict(base="0x0", size="0x1000")])],
    transport=dict(data_width=64, packet_limits=[
        dict(source="s0", target="t0", max_bytes=8192, boundary_bytes=8192)]),
    connectivity="all", output=dict(backend="verilog", language="verilog_2001"),
)

CASE = dict(
    name="packet_caps", contracts=["AXI.WIDTH.ENDPOINT"],
    dut=dict(source="cli", config=CONFIG),
    bfms=[dict(name="s0", kind="axi_master", endpoint="initiator:s0"),
          dict(name="t0", kind="axi_slave", endpoint="target:t0", salt=7)],
    model=dict(routes=nlconfig.routes(CONFIG), keeps_decerr=True,
               targets=nlconfig.targets(CONFIG, error_data_zero=True)),
)


def scenario(t, seed):
    t.reset(8)
    t.delay(8)
    # A four-bit AxLEN holds at most 16 beats. The first target beat keeps
    # the unaligned start, then the next two packets begin on word boundaries.
    pieces = [[0x181, 15, 2, 1], [0x1c0, 15, 2, 1], [0x200, 7, 2, 1]]
    t.write("s0", 0x181, size=2, beats=40, id=1, cache=2, pieces=pieces)
    t.drain(limit=2000, label="BOUNDED_WRITE")
    t.read("s0", 0x181, size=2, beats=40, id=2, cache=2, pieces=pieces)
    t.drain(limit=2000, label="BOUNDED_READ")
    t.end()
