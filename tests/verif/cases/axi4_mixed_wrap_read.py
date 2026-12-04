"""Mixed-width sources retain their own narrow WRAP response shape."""

from nlverif import config as nlconfig


def companion(capacity):
    cfg = dict(
        schema_version=10, name=f"mixed_wrap_read_{capacity}", address_width=16,
        clock_gating=False, reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n")],
        initiators=[dict(name=name, clock_domain="main", protocol="axi4", data_width=bits,
                         id_width=2, len_width=8, max_outstanding=4)
                    for name, bits in (("s0", 64), ("s1", 32))],
        targets=[dict(name="t0", clock_domain="main", protocol="axi4", data_width=32,
                      id_width=3, len_width=8, max_outstanding=capacity, attributes="amba",
                      mappings=[dict(base="0x0", size="0x1000")])],
        connectivity="all", output=dict(backend="verilog", language="verilog_2001"))
    return dict(label=f"capacity{capacity}", dut=dict(source="cli", config=cfg),
                bfms=[dict(name=s, kind="axi_master", endpoint="initiator:" + s)
                      for s in ("s0", "s1")] +
                     [dict(name="t0", kind="axi_slave", endpoint="target:t0", salt=7)],
                model=dict(routes=nlconfig.routes(cfg), keeps_decerr=True,
                           targets=nlconfig.targets(cfg, cache="amba", prot=True)))


def same_width_mixed(dispatch):
    label = "dispatch_same_width" if dispatch else "aligned_same_width"
    t0 = dict(name="t0", clock_domain="main", protocol="axi4", data_width=32,
              id_width=3, len_width=8, max_outstanding=4, attributes="amba",
              mappings=[dict(base="0x0", size="0x4000")])
    if dispatch:
        t0["pipes"] = {"dispatch": True}
    t1 = dict(name="t1", clock_domain="main", protocol="axi4", data_width=64,
              id_width=3, len_width=8, max_outstanding=4, attributes="amba",
              mappings=[dict(base="0x4000", size="0x4000")])
    cfg = dict(
        schema_version=10, name=f"mixed_wrap_{label}", address_width=20,
        clock_gating=False, reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n")],
        initiators=[dict(name="s0", clock_domain="main", protocol="axi4", data_width=32,
                         id_width=3, len_width=8, max_outstanding=4)],
        targets=[t0, t1], connectivity="all",
        output=dict(backend="verilog", language="verilog_2001"))

    def oracle(checker, events, sources, targets):
        out = []
        t0_reads = [x for x in targets if x.port == "t0" and x.dir == "r"]
        t0_writes = [x for x in targets if x.port == "t0" and x.dir == "w"]
        if not any(x.addr == 0x100 and x.length == 4 and x.size == 2 and x.burst == 2
                   for x in t0_reads):
            out.append(dict(detail="missing merged 4x4B WRAP read at 0x100",
                            got=[(hex(x.addr), x.length, x.size, x.burst) for x in t0_reads[:6]]))
        if not any(x.addr == 0x104 and x.length == 4 and x.size == 2 and x.burst == 2
                   for x in t0_writes):
            out.append(dict(detail="missing merged 4x4B shifted WRAP write at 0x104",
                            got=[(hex(x.addr), x.length, x.size, x.burst) for x in t0_writes[:6]]))
        if any(x.burst == 2 and x.length == 16 and x.size == 0 for x in t0_reads + t0_writes):
            out.append(dict(detail="unmerged 16x1B WRAP reached same-width target"))
        ar_cycle, last_r_cycle = None, None
        for e in events:
            if e.get("k") != "hs" or e.get("p") != "s0":
                continue
            if ar_cycle is None and e.get("ch") == "ar" and int(e["a"], 16) == 0x103:
                ar_cycle = e["c"]
            elif ar_cycle is not None and e.get("ch") == "r" and e.get("l"):
                last_r_cycle = e["c"]
                break
        if ar_cycle is None or last_r_cycle is None or (last_r_cycle - ar_cycle) > 30:
            out.append(dict(detail="slow target narrow WRAP read tail latency regressed",
                            ar_cycle=ar_cycle, last_r_cycle=last_r_cycle))
        return out

    return dict(label=label, dut=dict(source="cli", config=cfg),
                bfms=[dict(name="s0", kind="axi_master", endpoint="initiator:s0"),
                      dict(name="t0", kind="axi_slave", endpoint="target:t0", salt=7),
                      dict(name="t1", kind="axi_slave", endpoint="target:t1", salt=11)],
                model=dict(routes=nlconfig.routes(cfg), keeps_decerr=True,
                           targets=nlconfig.targets(cfg, cache="amba", prot=True)),
                oracle=oracle, scenario_args=dict(mode="same_width"))


def source_wrap_replay(slots):
    variant = same_width_mixed(False)
    variant["label"] = "source_wrap_replay" if slots == 4 else f"source_wrap_{slots}_slots"
    variant["dut"]["config"]["initiators"][0]["max_outstanding"] = slots
    variant["dut"]["config"]["targets"][0]["max_outstanding"] = 32
    variant["scenario_args"] = dict(mode="source_replay", slots=slots)

    def oracle(checker, events, sources, targets):
        ars = [(x.addr, x.length, x.size, x.burst)
               for x in targets if x.port == "t0" and x.dir == "r"]
        starts = [0x100, 0x120] + [0x200 + 0x20 * i for i in range(slots)]
        expected = [(addr, 4, 2, 2) for addr in starts]
        if ars != expected:
            return [dict(detail="packed WRAP target AR sequence", expected=expected, got=ars)]
        return []

    variant["oracle"] = oracle
    return variant


CASE = dict(name="axi4_mixed_wrap_read", contracts=["AXI.OUTLET.FRAMING"],
            configs=[companion(k) for k in (1, 3, 4)] +
                    [same_width_mixed(True), same_width_mixed(False)] +
                    [source_wrap_replay(slots) for slots in (1, 4, 8)],
            max_cycles=30000,
            negative_runs_all=True,
            faults=[dict(id="missing_last", op="text", contract="AXI.OUTLET.FRAMING",
                         subs=[(r"^assign nl_i_s0_rlast = .*;$",
                                "assign nl_i_s0_rlast = 1'b0;", 1)],
                         expect=["AXI.R.LAST", "SOURCE_R_LAST"])])


def scenario(t, seed, mode="mixed", slots=4):
    t.reset(8)
    t.delay(8)
    if mode == "source_replay":
        t.set("t0", "r_rate", 25)
        for addr, beats, size in ((0x103, 16, 0), (0x122, 8, 1)):
            t.read("s0", addr, beats=beats, size=size, burst="wrap", id=1, cache=3)
            t.drain(limit=400, label="SLOW_PACKED_WRAP")
        t.set("t0", "r_rate", 100)
        t.set("t0", "r_ilv", 1)
        t.ready("s0", "r", "modulo", 3, 0)
        for index in range(slots):
            t.read("s0", 0x203 + 0x20 * index, beats=16, size=0, burst="wrap", id=index, cache=3)
        t.drain(limit=800, label="INTERLEAVED_PACKED_WRAP")
        t.end()
        return
    if mode == "same_width":
        t.set("t0", "r_rate", 25)
        t.set("t0", "b_rate", 25)
        t.read("s0", 0x103, beats=16, size=0, burst="wrap", id=3, cache=3)
        t.drain(limit=400, label="SLOW_WRAP_READ")
        t.write("s0", 0x103, beats=16, size=0, burst="wrap", id=3, cache=3)
        t.drain(limit=400, label="SLOW_WRAP_WRITE_SHIFT1")
        t.write("s0", 0x102, beats=16, size=0, burst="wrap", id=2, cache=3)
        t.drain(limit=400, label="SLOW_WRAP_WRITE_SHIFT2")
        t.write("s0", 0x100, beats=16, size=0, burst="wrap", id=1, cache=3)
        t.drain(limit=400, label="SLOW_WRAP_WRITE_ALIGNED")
        t.write("s0", 0x202, beats=4, size=1, burst="wrap", id=4, cache=3)
        t.read("s0", 0x202, beats=4, size=1, burst="wrap", id=4, cache=3)
        t.drain(limit=400, label="SLOW_WRAP_2WORD")
        t.read("s0", 0x4103, beats=16, size=0, burst="wrap", id=5, cache=3)
        t.write("s0", 0x4103, beats=16, size=0, burst="wrap", id=5, cache=3)
        t.drain(limit=600, label="WIDE_PEER_WRAP")
        # Full K=4 concurrent aligned WRAP reads and shifted WRAP writes under R/B backpressure.
        t.set("t0", "r_ilv", 1)
        t.ready("s0", "r", "modulo", 3, 0)
        t.ready("s0", "b", "modulo", 5, 0)
        for k in range(4):
            t.read("s0", 0x303 + k * 0x10, beats=16, size=0, burst="wrap", id=k, cache=3)
        t.drain(limit=1200, label="CONCURRENT_K4_WRAP_READS")
        for k in range(4):
            t.write("s0", 0x403 + k * 0x10, beats=16, size=0, burst="wrap", id=k, cache=3)
        t.drain(limit=1200, label="CONCURRENT_K4_WRAP_WRITES")
        t.end()
        return
    t.set("t0", "r_ilv", 1)
    t.ready("s0", "r", "modulo", 3, 0)
    for source in ("s0", "s1"):
        for size in (0, 1, 2):
            for beats in (2, 4, 8, 16):
                for offset in range(0, 4, 1 << size):
                    t.read(source, 0x100 + offset, size=size, beats=beats, burst="wrap",
                           id=1, cache=3)
                    t.read(source, 0x300, beats=2, id=1, cache=3)
                    t.drain(limit=1000, label="WRAP_AND_SAME_ID_FOLLOWER")
    for k in range(8):
        for source in ("s0", "s1"):
            t.read(source, 0x202, size=1, beats=16, burst="wrap", id=k % 4, cache=3)
    t.drain(limit=4000, label="MIXED_CONCURRENT")
    t.end()
