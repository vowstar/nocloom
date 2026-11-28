"""Wishbone byte lanes and termination in 32-bit and 64-bit networks."""

from pathlib import Path
import sys

from nlverif import config as nlconfig

sys.path.insert(0, str(Path(__file__).resolve().parent))
from wishbone import configuration


NETWORK = int(globals().get("PARAMS", {}).get("network", "32"))
CONTRACTS = ["AXI.ROUTE.LOCAL_OFFSET", "AXI.ERR.READ_ZERO", "AXI.W.UNSTROBED_ZERO"]


def variant(source, target, mode):
    word = mode != "classic"
    retry = mode == "feedback"
    cfg = configuration("wishbone", "wishbone", "word" if word else "byte", retry=retry)
    cfg["transport"] = dict(data_width=NETWORK)
    for width, endpoint in zip((source, target), cfg["initiators"] + cfg["targets"]):
        endpoint["data_width"] = width
        if mode == "pipelined":
            endpoint["cycles"] = mode
        elif mode == "feedback":
            endpoint["burst_tags"] = True
    if source == 64:
        fault = dict(id="upper_read", op="text", contract=CONTRACTS[1],
                     expect=["SOURCE_R_DATA"],
                     subs=[(r"^(assign nl_i_s0_dat_r = )([^;]+);$",
                            r"\1(\2 ^ 64'h0100000000000000);", 1)])
    elif target == 64:
        fault = dict(id="upper_select", op="text", contract=CONTRACTS[2],
                     expect=["TARGET_WRITE_BYTES", "TARGET_UNSTROBED_DATA"],
                     subs=[(r"^(assign nl_t_t0_sel = )([^;]+);$",
                            r"\1(\2 & 8'h0f);", 1)])
    else:
        fault = dict(id="read_data", op="text", contract=CONTRACTS[1],
                     expect=["SOURCE_R_DATA"],
                     subs=[(r"^(assign nl_i_s0_dat_r = )([^;]+);$",
                            r"\1(\2 ^ 32'h01000000);", 1)])
    offset = dict(id="address", op="text", contract=CONTRACTS[0],
                  expect=["TARGET_UNATTRIBUTED", "TARGET_WRITE_BYTES"],
                  subs=[(r"^(assign nl_t_t0_adr = )([^;]+);$",
                         r"\1(\2 ^ 32'h00000040);", 1)])
    return dict(label=f"{source}_{target}_{mode}", dut=dict(source="cli", config=cfg),
                bfms=[dict(name="s0", kind="wishbone_master", endpoint="initiator:s0",
                           word=word, pipelined=mode == "pipelined"),
                      dict(name="t0", kind="wishbone_slave", endpoint="target:t0", salt=3,
                           word=word, retry=retry, pipelined=mode == "pipelined")],
                model=dict(routes=nlconfig.routes(cfg), keeps_decerr=nlconfig.keeps_decerr(cfg),
                           targets=nlconfig.targets(cfg, error_data_zero=True)),
                scenario_args=dict(source=source), faults=[offset, fault])


CASE = dict(name=f"wishbone_widths_{NETWORK}", contracts=CONTRACTS, negative_faults_all=True,
            configs=[variant(source, target, mode)
                     for mode in ("classic", "pipelined", "feedback")
                     for source, target in ((64, 64), (64, 32), (32, 64))]
                    + ([variant(32, 32, "classic")] if NETWORK == 64 else []))


def scenario(tape, seed, source):
    word_size = source.bit_length() - 4
    tape.reset(8)
    tape.delay(10)
    tape.set("t0", "wait", 2)
    high_word = 0x1114 if source == 32 else 0x1110
    for addr, keep in ((0x1100, 255), (0x1108, 161), (high_word, 15), (0x1118, 0)):
        tape.write("s0", addr, size=word_size, strobe="keep", keep=keep, prot=2)
        tape.drain()
        tape.set("s0", "read_sel", 0)
        tape.read("s0", addr, size=word_size, prot=2)
        tape.drain()
    for size in range(word_size):
        tape.read("s0", 0x1108 + (1 << word_size) - (1 << size), size=size, prot=2)
        tape.drain()
    tape.set("t0", "err_default", 1)
    tape.read("s0", 0x1100, size=0, resp=2, prot=2)
    tape.drain()
    tape.set("t0", "err_default", 0)
    tape.read("s0", 0x1100, size=0, prot=2)
    tape.drain()
    tape.end()
