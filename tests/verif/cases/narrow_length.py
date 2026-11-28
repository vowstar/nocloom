"""Narrow bursts of a source narrower than its target, at a target with a short AxLEN, on a network
as wide as the target (--param target=axi4|axi3 len=<target AxLEN bits> network=<bits>).

The 32-bit source writes and reads INCR bursts of every size from 1 to 256 beats, aligned and
unaligned, Modifiable or not, through the 64-bit target t0. The target merges the narrow beats
into its own words, so that no target burst exceeds its AxLEN. Judged by the monitors (WLAST and
RLAST at the target, AxLEN within its field) and the offline checker (every byte and response)."""

import random

from nlverif import config as nlconfig

PARAMS = globals().get("PARAMS", {})
TARGET = PARAMS.get("target", "axi4")
LEN = int(PARAMS.get("len", "4"))
NETWORK = int(PARAMS.get("network", "64"))
BASE = 0x1000

CONFIG = dict(
    schema_version=10, name="narrow_length", address_width=32,
    reset_ports=[dict(name="reset_n")], test_ports=[dict(name="test")],
    clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n",
                        test_port="test")],
    initiators=[dict(name="s0", clock_domain="main", protocol="axi4", data_width=32,
                     id_width=2, len_width=8)],
    targets=[dict(name="t0", clock_domain="main", protocol=TARGET, data_width=64, len_width=LEN,
                  id_width=2, attributes="amba", mappings=[dict(base=hex(BASE), size="0x1000")])],
    transport=dict(data_width=NETWORK), connectivity="all",
    output=dict(backend="verilog", language="verilog_2001"))

CASE = dict(
    name=f"narrow_length_{TARGET}_{LEN}_{NETWORK}", contracts=["AXI.WIDTH.ENDPOINT"],
    dut=dict(source="cli", config=CONFIG),
    bfms=[dict(name="s0", kind="axi_master", endpoint="initiator:s0"),
          dict(name="t0", kind="axi_slave", endpoint="target:t0", salt=5)],
    model=dict(routes=nlconfig.routes(CONFIG), keeps_decerr=nlconfig.keeps_decerr(CONFIG),
               targets=nlconfig.targets(CONFIG, error_data_zero=True)),
    seeds=[1, 2],
    max_cycles=2000000,
)


def scenario(t, seed):
    rnd = random.Random(seed)
    t.reset(8)
    t.delay(8)
    shapes = [(beats, size) for size in (0, 1, 2) for beats in (16, 17, 33, 64, 256)]
    shapes += [(1 + rnd.randrange(256), rnd.randrange(3)) for _ in range(12)]
    for k, (beats, size) in enumerate(shapes):
        while beats << size > 0xF00:
            beats //= 2
        offset = rnd.randrange(0x1000 - (beats << size) + 1)
        if k % 2:
            offset = offset >> size << size
        cache = (3, 0, 2)[k % 3]
        t.write("s0", BASE + offset, beats=beats, size=size, id=k % 4, cache=cache, prot=2,
                strobe="mix")
        t.drain(limit=40000, label="WRITE")
        t.read("s0", BASE + offset, beats=beats, size=size, id=(k + 1) % 4, cache=cache, prot=2)
        t.drain(limit=40000, label="READ")
    t.end()
