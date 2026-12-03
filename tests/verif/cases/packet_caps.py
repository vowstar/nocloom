"""Packet length caps and sub-4 KiB packet boundary splitting."""

from nlverif import config as nlconfig


def net64_config():
    cfg = dict(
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
    return dict(
        label="cap_net64", dut=dict(source="cli", config=cfg),
        bfms=[dict(name="s0", kind="axi_master", endpoint="initiator:s0"),
              dict(name="t0", kind="axi_slave", endpoint="target:t0", salt=7)],
        model=dict(routes=nlconfig.routes(cfg), keeps_decerr=True,
                   targets=nlconfig.targets(cfg, error_data_zero=True)),
        scenario_args=dict(mode="net64"),
    )


def boundary_config(label, boundary, default_target=False):
    source = dict(name="s0", clock_domain="main", protocol="axi4", data_width=32,
                  len_width=8, id_width=3, max_outstanding=4)
    if default_target:
        source["default_target"] = "t0"
    cfg = dict(
        schema_version=10, name=f"packet_{label}", address_width=20, clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n")],
        initiators=[source],
        targets=[dict(name="t0", clock_domain="main", protocol="axi4", data_width=32, len_width=8,
                      id_width=3, max_outstanding=4, attributes="amba",
                      mappings=[dict(base="0x0", size="0x4000")])],
        transport=dict(packet_limits=[
            dict(source="s0", target="t0", boundary_bytes=boundary)]),
        connectivity="all", output=dict(backend="verilog", language="verilog_2001"),
    )

    def oracle(checker, events, sources, targets):
        out = []
        t0_aw = [(x.addr, x.length, x.size, x.burst) for x in targets if x.port == "t0" and x.dir == "w"]
        t0_ar = [(x.addr, x.length, x.size, x.burst) for x in targets if x.port == "t0" and x.dir == "r"]
        if boundary == 2048:
            for kind, got in (("aw", t0_aw), ("ar", t0_ar)):
                for want in ((0x7f8, 2, 2, 1), (0x800, 10, 2, 1),
                             (0x7fc, 1, 2, 1), (0x800, 5, 2, 1),
                             (0x7f1, 4, 2, 1), (0x800, 2, 2, 1)):
                    if want not in got:
                        out.append(dict(detail=f"missing 2KiB split {kind} segment", want=want, got=got[:10]))
        elif boundary == 512:
            for kind, got in (("aw", t0_aw), ("ar", t0_ar)):
                for want in ((0x1f8, 2, 2, 1), (0x200, 10, 2, 1),
                             (0x7f8, 2, 2, 1), (0x800, 10, 2, 1)):
                    if want not in got:
                        out.append(dict(detail=f"missing 512B split {kind} segment", want=want, got=got[:10]))
        elif boundary == 4096:
            for kind, got in (("aw", t0_aw), ("ar", t0_ar)):
                if (0x7f8, 12, 2, 1) not in got:
                    out.append(dict(detail=f"4KiB no-split {kind} unexpectedly divided", got=got[:8]))
        return out

    return dict(
        label=label, dut=dict(source="cli", config=cfg),
        bfms=[dict(name="s0", kind="axi_master", endpoint="initiator:s0"),
              dict(name="t0", kind="axi_slave", endpoint="target:t0", salt=13)],
        model=dict(routes=nlconfig.routes(cfg), keeps_decerr=nlconfig.keeps_decerr(cfg),
                   targets=nlconfig.targets(cfg, error_data_zero=True)),
        oracle=oracle,
        scenario_args=dict(mode=label),
    )


CASE = dict(
    name="packet_caps", contracts=["AXI.WIDTH.ENDPOINT"],
    configs=[
        net64_config(),
        boundary_config("boundary_2k", 2048),
        boundary_config("boundary_512", 512),
        boundary_config("boundary_4k_nosplit", 4096, default_target=True),
    ],
    max_cycles=12000,
)


def scenario(t, seed, mode="net64"):
    t.reset(8)
    t.delay(8)
    if mode == "net64":
        # A four-bit AxLEN holds at most 16 beats. The first target beat keeps
        # the unaligned start, then the next two packets begin on word boundaries.
        pieces = [[0x181, 15, 2, 1], [0x1c0, 15, 2, 1], [0x200, 7, 2, 1]]
        t.write("s0", 0x181, size=2, beats=40, id=1, cache=2, pieces=pieces)
        t.drain(limit=2000, label="BOUNDED_WRITE")
        t.read("s0", 0x181, size=2, beats=40, id=2, cache=2, pieces=pieces)
        t.drain(limit=2000, label="BOUNDED_READ")
        t.end()
        return
    if mode == "boundary_2k":
        p_7f8 = [[0x7f8, 1, 2, 1], [0x800, 9, 2, 1]]
        t.write("s0", 0x7f8, size=2, beats=12, id=3, cache=3, strobe="keep", keep=5, pieces=p_7f8)
        t.drain(limit=600, label="SPLIT_2K_W_7F8")
        t.read("s0", 0x7f8, size=2, beats=12, id=3, cache=3, pieces=p_7f8)
        t.drain(limit=600, label="SPLIT_2K_R_7F8")
        p_7fc = [[0x7fc, 0, 2, 1], [0x800, 4, 2, 1]]
        t.write("s0", 0x7fc, size=2, beats=6, id=1, cache=3, strobe="keep", keep=0xa, pieces=p_7fc)
        t.read("s0", 0x7fc, size=2, beats=6, id=2, cache=3, pieces=p_7fc)
        t.drain(limit=800, label="SPLIT_2K_7FC")
        p_7f1 = [[0x7f1, 3, 2, 1], [0x800, 1, 2, 1]]
        t.write("s0", 0x7f1, size=2, beats=6, id=4, cache=3, strobe="keep", keep=0xf, pieces=p_7f1)
        t.read("s0", 0x7f1, size=2, beats=6, id=5, cache=3, pieces=p_7f1)
        t.drain(limit=800, label="SPLIT_2K_7F1")
        t.ready("s0", "r", "modulo", 3, 0)
        t.ready("s0", "b", "modulo", 5, 0)
        t.write("s0", 0x17f8, size=2, beats=12, id=6, cache=3, strobe="keep", keep=0xd,
                pieces=[[0x17f8, 1, 2, 1], [0x1800, 9, 2, 1]])
        t.read("s0", 0x17f8, size=2, beats=12, id=7, cache=3,
               pieces=[[0x17f8, 1, 2, 1], [0x1800, 9, 2, 1]])
        t.write("s0", 0x100, size=2, beats=8, id=0, cache=3, pieces=[[0x100, 7, 2, 1]])
        t.read("s0", 0x100, size=2, beats=8, id=1, cache=3, pieces=[[0x100, 7, 2, 1]])
        t.drain(limit=1200, label="SPLIT_2K_CONCURRENT_BP")
        t.end()
        return
    if mode == "boundary_512":
        p_1f8 = [[0x1f8, 1, 2, 1], [0x200, 9, 2, 1]]
        p_7f8 = [[0x7f8, 1, 2, 1], [0x800, 9, 2, 1]]
        t.write("s0", 0x1f8, size=2, beats=12, id=1, cache=3, strobe="keep", keep=5, pieces=p_1f8)
        t.read("s0", 0x1f8, size=2, beats=12, id=2, cache=3, pieces=p_1f8)
        t.write("s0", 0x7f8, size=2, beats=12, id=3, cache=3, strobe="keep", keep=7, pieces=p_7f8)
        t.read("s0", 0x7f8, size=2, beats=12, id=4, cache=3, pieces=p_7f8)
        t.drain(limit=1200, label="SPLIT_512")
        t.end()
        return
    # boundary_4k_nosplit: 4 KiB single-packet path + narrow multi-ID + backpressure + default miss.
    p_single = [[0x7f8, 11, 2, 1]]
    t.write("s0", 0x7f8, size=2, beats=12, id=3, cache=3, strobe="keep", keep=5, pieces=p_single)
    t.read("s0", 0x7f8, size=2, beats=12, id=3, cache=3, pieces=p_single)
    t.drain(limit=800, label="NOSPLIT_4K_7F8")
    t.ready("s0", "r", "modulo", 3, 0)
    t.ready("s0", "b", "modulo", 5, 0)
    t.write("s0", 0x9000, size=2, beats=4, id=1, cache=0, resp=3, target="none")
    t.read("s0", 0x9000, size=2, beats=4, id=2, cache=0, resp=3, target="none")
    for k in range(4):
        t.write("s0", 0x301 + k * 0x20, size=0, beats=7, id=k, cache=3, strobe="keep", keep=0xb)
        t.read("s0", 0x301 + k * 0x20, size=0, beats=7, id=k, cache=3)
    t.drain(limit=1600, label="NOSPLIT_4K_MISS_NARROW_BP")
    t.end()
