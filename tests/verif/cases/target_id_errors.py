"""Target error responses through each form of an AXI4 target outlet and each target ID policy
(--param form=... policy=... outstanding=...).

The target t0 answers SLVERR at local addresses with bit 9 set and DECERR with bit 10 set. Each
form fixes the source and t0 widths, whether a second target t1 (never addressed) shares the
network, whether t0's pairs carry a 16-byte packet limit and the network width. Phase 1 sends one
write and one read per response code. Phase 2 holds t0's B and R while the source opens four
writes and four reads of mixed codes, then releases them into slow source B and R ready, so that
each response stage of a pooled t0 holds two beats. Phase 3 sends 60 random bursts of 1 to 16
beats at random readiness. Judged by the monitors, the offline checker (response code, data and
bytes of every burst) and the expected codes of phases 1 and 2."""

import random

from nlverif import config as nlconfig

# form: source bits, t0 bits, t1 bits or 0, t0 packet bytes or 0, network bits or 0
FORMS = {
    "cut": (128, 32, 64, 0, 0),
    "cut_alone": (128, 32, 0, 0, 0),
    "up": (32, 128, 64, 0, 0),
    "up_alone": (32, 128, 0, 0, 0),
    "same": (32, 32, 64, 0, 0),
    "same_alone": (32, 32, 0, 0, 0),
    "split": (64, 32, 64, 16, 0),
    "split_alone": (64, 32, 0, 16, 0),
    "net64": (32, 64, 32, 0, 64),
}
# policy: t0 id_width
POLICIES = {"pooled": 1, "automatic": 4, "fields": 4, "folded": 2}

PARAMS = globals().get("PARAMS", {})
FORM = PARAMS.get("form", "cut")
POLICY = PARAMS.get("policy", "pooled")
# Bursts the source keeps in flight.
OUTSTANDING = int(PARAMS.get("outstanding", "4"))
SOURCE, T0, T1, PACKET, NETWORK = FORMS[FORM]
SLVERR, DECERR = 0x200, 0x400


def configuration():
    face = dict(clock_domain="main", protocol="axi4", len_width=8)
    t0 = dict(face, name="t0", data_width=T0, id_width=POLICIES[POLICY], id_policy=POLICY,
              max_outstanding=4, attributes="amba", mappings=[dict(base="0x0", size="0x10000")])
    transport = {}
    if PACKET:
        transport["packet_limits"] = [dict(source="s0", target="t0", max_bytes=PACKET)]
    if NETWORK:
        transport["data_width"] = NETWORK
    return dict(
        schema_version=10, name="target_id_errors", address_width=32,
        reset_ports=[dict(name="reset_n")], test_ports=[dict(name="test")],
        clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n",
                            test_port="test")],
        initiators=[dict(face, name="s0", data_width=SOURCE, id_width=2,
                         max_outstanding=OUTSTANDING)],
        targets=[t0] + ([dict(face, name="t1", data_width=T1, attributes="amba",
                              mappings=[dict(base="0x100000", size="0x1000")])] if T1 else []),
        transport=transport, connectivity="all",
        output=dict(backend="verilog", language="verilog_2001"))


CONFIG = configuration()
CASE = dict(
    name=f"target_id_errors_{FORM}_{POLICY}_{OUTSTANDING}",
    contracts=["AXI.MERGE.SEVERITY", "AXI.ERR.READ_ZERO"],
    dut=dict(source="cli", config=CONFIG),
    bfms=[dict(name="s0", kind="axi_master", endpoint="initiator:s0"),
          dict(name="t0", kind="axi_slave", endpoint="target:t0", salt=3)]
    + ([dict(name="t1", kind="axi_slave", endpoint="target:t1", salt=4)] if T1 else []),
    model=dict(routes=nlconfig.routes(CONFIG), keeps_decerr=nlconfig.keeps_decerr(CONFIG),
               targets=nlconfig.targets(CONFIG, error_data_zero=True)),
    seeds=[1, 2],
    max_cycles=200000,
)


def code(address):
    return 2 if address & SLVERR else 3 if address & DECERR else 0


def scenario(t, seed):
    rnd = random.Random(seed)
    size = (SOURCE // 8).bit_length() - 1
    t.set("t0", "errm0_mask", SLVERR)
    t.set("t0", "errm0_match", SLVERR)
    t.set("t0", "errm0_code", 2)
    t.set("t0", "errm1_mask", SLVERR | DECERR)
    t.set("t0", "errm1_match", DECERR)
    t.set("t0", "errm1_code", 3)
    if T1:
        for channel in ("aw", "w", "ar"):
            t.quiet("t1", channel, True)
    t.set("s0", "seed", 1000 * seed + 1)
    t.set("t0", "seed", 1000 * seed + 2)
    t.reset(8)
    t.delay(8)
    t.mark("phase", 1)
    for k, address in enumerate((0x100, 0x100 | SLVERR, 0x100 | DECERR)):
        t.write("s0", address, beats=2, id=k, resp=code(address))
        t.drain(limit=4000, label="PHASE1_WRITE")
        t.read("s0", address, beats=2, id=k, resp=code(address))
        t.drain(limit=4000, label="PHASE1_READ")
    t.mark("phase", 2)
    t.gate("t0", "b", False)
    t.gate("t0", "r", False)
    t.ready("s0", "b", "modulo", 3, 0)
    t.ready("s0", "r", "modulo", 3, 0)
    for k, low in enumerate((SLVERR, 0, DECERR, SLVERR)):
        address = 0x2000 + 0x40 * k | low
        t.write("s0", address, beats=1 + k, size=min(size, 2), id=k, resp=code(address))
        t.read("s0", address, beats=1 + k, size=min(size, 2), id=3 - k, resp=code(address))
    t.delay(200)
    t.gate("t0", "b", True)
    t.gate("t0", "r", True)
    t.drain(limit=20000, label="PHASE2")
    t.mark("phase", 3)
    for channel in ("b", "r"):
        t.ready("s0", channel, "random", 20 + rnd.randrange(81))
    for channel in ("aw", "w", "ar"):
        t.ready("t0", channel, "random", 20 + rnd.randrange(81))
    for _ in range(60):
        beats = 1 + rnd.randrange(16)
        burst_size = rnd.randrange(size + 1)
        # Every byte of the burst in one 256-byte block, so that one code answers it.
        offset = rnd.randrange(0x100 - (beats << burst_size) + 1) >> burst_size << burst_size
        address = 0x4000 + rnd.randrange(0x40) * 0x100 + offset
        address = address & ~(SLVERR | DECERR) | (0, 0, SLVERR, DECERR)[rnd.randrange(4)]
        shape = dict(beats=beats, size=burst_size, id=rnd.randrange(4), resp=code(address))
        if rnd.randrange(2):
            t.write("s0", address, strobe="mix", **shape)
        else:
            t.read("s0", address, **shape)
    t.drain(limit=100000, label="PHASE3")
    t.end()
