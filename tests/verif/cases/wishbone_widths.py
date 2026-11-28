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


def tagged_oracle(checker, events, sources, targets):
    observed = [(int(e["a"], 16), e["cti"], e["bte"]) for e in events if e["k"] == "wb_tag"]
    linear = [(0x100 + 8*i, 7 if i in (15, 31, 39) else 2, 0) for i in range(40)]
    wrap = [(address, 7 if i == 3 else 2, 1)
            for i, address in enumerate((0x290, 0x298, 0x280, 0x288))]
    expected = linear + linear + wrap + wrap
    return [] if observed[:len(expected)] == expected else [
        dict(detail="64-bit tagged packet sequence", got=observed[:len(expected)], want=expected)]


def tagged_variant():
    cfg = configuration("axi4", "wishbone", "word", retry=True)
    cfg["transport"] = dict(data_width=NETWORK)
    cfg["initiators"][0].update(data_width=64, max_outstanding=4)
    cfg["targets"][0].update(data_width=64, burst_tags=True)
    fault = dict(id="classic_tags", op="text", contract=CONTRACTS[0], expect=["ORACLE"],
                 subs=[(r"^assign nl_t_t0_cti = [^;]+;$", "assign nl_t_t0_cti = 3'b0;", 1)])
    return dict(label="tagged_bursts", dut=dict(source="cli", config=cfg),
                bfms=[dict(name="s0", kind="axi_master", endpoint="initiator:s0"),
                      dict(name="t0", kind="wishbone_slave", endpoint="target:t0",
                           word=True, retry=True)],
                model=dict(routes=nlconfig.routes(cfg), keeps_decerr=nlconfig.keeps_decerr(cfg),
                           targets=nlconfig.targets(cfg, error_data_zero=True)),
                scenario_args=dict(tagged=True), oracle=tagged_oracle, faults=[fault])


CASE = dict(name=f"wishbone_widths_{NETWORK}", contracts=CONTRACTS, negative_faults_all=True,
            configs=[variant(source, target, mode)
                     for mode in ("classic", "pipelined", "feedback")
                     for source, target in ((64, 64), (64, 32), (32, 64))]
                    + ([variant(32, 32, "classic")] if NETWORK == 64 else [])
                    + [tagged_variant()])


def scenario(tape, seed, source=64, tagged=False):
    word_size = source.bit_length() - 4
    tape.reset(8)
    tape.delay(10)
    tape.set("t0", "wait", 2)
    if tagged:
        for n, (addr, beats, burst) in enumerate(
                ((0x1100, 40, "incr"), (0x1290, 4, "wrap"), (0x1343, 4, "incr"))):
            tape.write("s0", addr, size=3, beats=beats, burst=burst, id=n)
            tape.drain()
            tape.read("s0", addr, size=3, beats=beats, burst=burst, id=n+1)
            tape.drain()
        tape.end()
        return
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
