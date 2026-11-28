"""Target timeouts on a Wishbone target with burst tags.

An AXI4 source sends INCR, WRAP and FIXED bursts and single words to a tagged
target. The slave holds one chosen transfer (the first, a middle or the last
of the burst) until the timer expires. The slave then ends it late with ACK
or ERR, or never ends it. Each episode checks the source responses, the
number of bus transfers, the timer status and the bus after the late
termination: a transfer that announced another (CTI 001 or 010) is followed
by exactly one End-of-Burst transfer, then CYC stays low until the common
reset. A transfer that never ends keeps CYC and STB high until that reset.
The online checker of the target port judges B4 RULE 3.60, 4.20, 4.30, 4.35
and 4.40 through the timeout. Later work fails without a bus access, and
resource waits with STB low never expire."""
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
from wishbone import configuration
from nlverif import config as nlconfig

PARAMS = globals().get("PARAMS", {})
HUNG = 1_000_000
# kind: AXI burst, beats, start address, CTI of a nonfinal transfer (0: classic)
KINDS = {
    "incr8": ("incr", 8, 0x1100, 2),
    "incr2": ("incr", 2, 0x1140, 2),
    "wrap4": ("wrap", 4, 0x1208, 2),
    "wrap8": ("wrap", 8, 0x1234, 2),
    "wrap16": ("wrap", 16, 0x1284, 2),
    "fixed4": ("fixed", 4, 0x1300, 1),
    "single": ("incr", 1, 0x1340, 0),
}
# Each episode holds one transfer: kind, direction, its index and its end.
EPISODES = [(kind, direction, position, end)
            for kind, (_, beats, _, _) in KINDS.items()
            for direction in ("r", "w")
            for position in sorted({0, beats // 2, beats - 1})
            for end in ("ack", "err", "never")
            if end != "err" or position == beats // 2]


def expected_tags(kind, position, end):
    """CTI and BTE of each completed transfer of an episode."""
    shape, beats, addr, tag = KINDS[kind]
    bte = {4: 1, 8: 2, 16: 3}.get(beats, 0) if shape == "wrap" else 0
    planned = [(tag if i < beats - 1 else (7 if tag else 0), bte) for i in range(beats)]
    if end == "never":
        return planned[:position]
    if tag and position < beats - 1:
        return planned[:position + 1] + [(7, bte)]
    return planned[:position + 1]


def variant(label, error_on_expiry=True, unit="byte", ack=0, cycles=16, clocked=False, retry=False,
            exclusive=False):
    cfg = configuration("axi4", "wishbone", unit, clocked, retry)
    cfg["targets"][0].update(burst_tags=True, fixed_bursts="single",
                             timeout=dict(cycles=cycles,
                                          on_expiry="error" if error_on_expiry else "report"))
    if not error_on_expiry:
        # Unanswered bursts keep their source slots until reset. Later work needs more.
        cfg["transport"] = dict(max_outstanding=4)
    if exclusive:
        cfg["targets"][0].update(exclusive="network", exclusive_owner_flags=["owner"])
        cfg["initiators"][0]["user_flags"] = dict(owner=0)
        cfg["transport"] = dict(cfg.get("transport", {}), user_flags=["owner"])
    slave = dict(name="t0", kind="wishbone_slave", endpoint="target:t0",
                 clock="io" if clocked else "main", word=unit == "word",
                 sideband=("dut", "target:t0", "timed_out"))
    if retry:
        slave["retry"] = True
    return dict(label=label, dut=dict(source="cli", config=cfg),
                bfms=[dict(name="s0", kind="axi_master", endpoint="initiator:s0"), slave],
                clocks=dict(main=10.0, io=17.0),
                model=dict(routes=nlconfig.routes(cfg),
                           targets=nlconfig.targets(cfg, error_data_zero=True),
                           keeps_decerr=nlconfig.keeps_decerr(cfg)),
                scenario_args=dict(error_on_expiry=error_on_expiry, ack=ack, cycles=cycles,
                                   ratio=2 if clocked else 1, exclusive=exclusive))


def scenario(tape, seed, error_on_expiry=True, ack=0, cycles=16, ratio=1, exclusive=False):
    t = tape

    def episode(name):
        t.reset(8)
        t.delay(10 * ratio)
        t.mark("episode")
        t.expect_now("t0", "sideband", "==", 0, "RESET_CLEARS_EXPIRY")
        t.set("t0", "ack_mode", ack)
        t.set("t0", "base", 0)
        t.set("t0", "hang_at", 0)
        t.set("t0", "slow_wait", 0)
        t.set("t0", "ovr_i0", 0)
        t.set("t0", "ovr_c0", 0)
        # The status rises at the edge that ends the last counted cycle: the slave samples it
        # one edge later. An access that waits longer without the status fails.
        t.set("t0", "gap_hi", cycles + 1)
        t.ready("s0", "r", "always")
        t.ready("s0", "b", "always")
        t.quiet("s0", "b", False)
        t.quiet("s0", "r", False)

    def burst(direction, kind, **expect):
        shape, beats, addr, _ = KINDS[kind]
        if direction == "w":
            return t.write("s0", addr, beats=beats, size=2, burst=shape, prot=2, **expect)
        return t.read("s0", addr, beats=beats, size=2, burst=shape, prot=2, **expect)

    def later_work(direction):
        """After expiry: no access, SLVERR or no response. A shared bus target admits a later
        packet of the other direction only after every response left, so with on_expiry: report
        the later packet keeps the direction of the unanswered one."""
        if error_on_expiry:
            # A read packet last, so a late termination finds a read packet state.
            t.write("s0", 0x1410, beats=4, size=2, prot=2, resp=2, target="none")
            t.drain(limit=2000 * ratio, label="LATER_WORK_FAILS")
            t.read("s0", 0x1400, beats=4, size=2, prot=2, resp=2, target="none")
            t.drain(limit=2000 * ratio, label="LATER_WORK_FAILS")
        elif direction == "w":
            w = t.snap("s0", "w")
            t.write("s0", 0x1410, beats=4, size=2, prot=2)
            t.wait("s0", "w", "==", 4, since=w, limit=2000 * ratio, label="LATER_WRITE_ABSORBED")
            t.delay(100 * ratio)
        else:
            ar = t.snap("s0", "ar")
            t.read("s0", 0x1400, beats=4, size=2, prot=2)
            t.wait("s0", "ar", "==", 1, since=ar, limit=2000 * ratio, label="LATER_READ_ABSORBED")
            t.delay(100 * ratio)

    # Waits without STB do not count: the read response slots stay full for many
    # timer periods, and the burst then completes without expiry.
    episode("backpressure")
    t.ready("s0", "r", "never")
    t.read("s0", 0x1100, beats=32, size=2, prot=2)
    t.delay(cycles * 8 * ratio)
    t.expect_now("t0", "sideband", "==", 0, "PAUSE_DOES_NOT_COUNT")
    t.expect_now("t0", "psel", "==", 0, "PAUSE_DOES_NOT_COUNT")
    t.expect_now("t0", "cyc", "==", 1, "PAUSE_DOES_NOT_COUNT")
    t.ready("s0", "r", "always")
    t.drain(limit=2000 * ratio, label="PAUSED_BURST_COMPLETES")
    t.expect_now("t0", "sideband", "==", 0, "PAUSE_DOES_NOT_COUNT")

    # A transfer that waits one cycle less than the limit completes normally.
    episode("slow_below_limit")
    t.set("t0", "hang_at", 3)
    t.set("t0", "slow_wait", cycles - 1)
    burst("r", "incr8")
    burst("w", "wrap8")
    t.drain(limit=2000 * ratio, label="SLOW_BELOW_LIMIT")
    t.expect_now("t0", "sideband", "==", 0, "SLOW_BELOW_LIMIT")

    for index, (kind, direction, position, end) in enumerate(EPISODES):
        _, beats, _, tag = KINDS[kind]
        owed = tag != 0 and position < beats - 1
        episode(f"{kind}_{direction}_{position}_{end}")
        t.mark("burst", index)
        t.set("t0", "hang_at", position + 1)
        t.set("t0", "slow_wait", HUNG)
        if end == "err":
            t.set("t0", "ovr_i0", position + 1)
            t.set("t0", "ovr_c0", 1)
        a = t.snap("t0", "access")
        if error_on_expiry:
            if direction == "r":
                burst("r", kind, beat_resps=[0] * position + [2] * (beats - position),
                      target="any", late_access=True)
            else:
                burst("w", kind, resp=2, target="any", late_access=True)
        else:
            burst(direction, kind)
        t.wait("t0", "sideband", "==", 1, limit=(cycles + 100) * ratio,
               label="EXPIRED")
        if error_on_expiry:
            t.drain(limit=2000 * ratio, label="ANSWERED_WHILE_HELD")
        else:
            t.quiet("s0", "b", True)
            t.quiet("s0", "r", True)
        t.expect_now("t0", "access", "==", position, "DONE_BEFORE_EXPIRY", since=a)
        t.expect_now("t0", "psel", "==", 1, "TRANSFER_HELD")
        later_work(direction)
        t.expect_now("t0", "access", "==", position, "NO_ACCESS_AFTER_EXPIRY",
                     since=a)
        if end == "never":
            t.delay(cycles * 4 * ratio)
            t.expect_now("t0", "psel", "==", 1, "NEVER_TERMINATES")
            t.mark("held")
            t.delay(20 * ratio)
            continue
        t.set("t0", "slow_wait", 0)
        count = position + 1 + int(owed)
        t.wait("t0", "access", "==", count, since=a, limit=100 * ratio,
               label="LATE_TERMINATION_ENDS_BURST")
        t.wait("t0", "cyc", "==", 0, limit=100 * ratio, label="CYC_FALLS")
        t.mark("closed")
        t.delay(40 * ratio)
        t.expect_now("t0", "access", "==", count, "NOTHING_AFTER_BURST_END",
                     since=a)
        t.expect_now("t0", "sideband", "==", 1, "STAYS_FAILED")
    if exclusive:
        # The network monitor after expiry: a reserved exclusive write fails without EXOKAY,
        # an unreserved one answers OKAY, and neither reaches the bus.
        episode("exclusive")
        t.read("s0", 0x1300, lock=1, id=1, prot=2, resp=1)
        t.drain(limit=2000 * ratio, label="EXCLUSIVE_RESERVED")
        t.set("t0", "hang_at", 4)
        t.set("t0", "slow_wait", HUNG)
        a = t.snap("t0", "access")
        burst("r", "incr8", beat_resps=[0] * 2 + [2] * 6, target="any", late_access=True)
        t.wait("t0", "sideband", "==", 1, limit=(cycles + 100) * ratio, label="EXPIRED")
        t.drain(limit=2000 * ratio, label="ANSWERED_WHILE_HELD")
        t.write("s0", 0x1300, lock=1, id=1, prot=2, resp=2, target="none")
        t.drain(limit=2000 * ratio, label="RESERVED_WRITE_FAILS")
        t.write("s0", 0x1300, lock=1, id=1, prot=2, resp=0, target="none")
        t.drain(limit=2000 * ratio, label="UNRESERVED_WRITE_OKAY")
        t.expect_now("t0", "access", "==", 2, "NO_ACCESS_AFTER_EXPIRY", since=a)
        t.set("t0", "slow_wait", 0)
        t.wait("t0", "access", "==", 4, since=a, limit=100 * ratio,
               label="LATE_TERMINATION_ENDS_BURST")
        t.wait("t0", "cyc", "==", 0, limit=100 * ratio, label="CYC_FALLS")
    episode("recovered")
    burst("r", "wrap16")
    burst("w", "incr8")
    t.drain(limit=2000 * ratio, label="RECOVERED")
    t.end()


def oracle(checker, events, sources, targets):
    """CYC stays low from a closed burst and high from a held transfer until the next reset."""
    marks = checker.tape["marks"]
    levels = [(e["t"], e["v"]) for e in events
              if e.get("p") == "t0" and e.get("k") == "lv" and e.get("ch") == "cyc"]
    resets = sorted(e["t"] for e in events
                    if e.get("p") == "t0" and e.get("k") == "rst" and e.get("v") == 0)
    # The slave logs a CYC change at the target clock edge after the tape saw it.
    period = checker.bench["bfms"]["t0"]["period_ps"]
    out = []
    starts = sorted(e["t"] for e in events if e.get("k") == "mk" and marks[e["m"]] == "episode")
    tags = [e for e in events if e.get("p") == "t0" and e.get("k") == "wb_tag"]
    accesses = [e for e in events
                if e.get("p") == "t0" and e.get("k") == "hs" and e.get("ch") == "apb"]
    for e in events:
        if e.get("k") != "mk" or marks[e["m"]] != "burst":
            continue
        kind, _, position, end = EPISODES[e["v"]]
        until = next((time for time in starts if time > e["t"]), float("inf"))
        got = [(x["cti"], x["bte"]) for x in tags if e["t"] < x["t"] < until]
        if got != expected_tags(kind, position, end):
            out.append(dict(detail="transfer tags", episode=EPISODES[e["v"]], got=got,
                            want=expected_tags(kind, position, end)))
        # Each bus write, the End-of-Burst transfer included, carries its own source beat.
        source = next((s for s in sources if s.dir == "w" and s.addr == KINDS[kind][2] and
                       s.issued_t is not None and e["t"] < s.issued_t < until), None)
        writes = [int(x["d"], 16) for x in accesses if x["w"] and e["t"] < x["t"] < until]
        if source is not None and writes != [data & 0xFFFFFFFF
                                             for data, _ in source.beats[:len(writes)]]:
            out.append(dict(detail="written data", episode=EPISODES[e["v"]]))
    for e in events:
        if e.get("k") != "mk" or marks[e["m"]] not in ("closed", "held"):
            continue
        want = 0 if marks[e["m"]] == "closed" else 1
        start = e["t"] + period
        until = next((r for r in resets if r > e["t"]), float("inf"))
        level = next((v for time, v in reversed(levels) if time <= start), 0)
        changes = [time for time, v in levels if start < time < until]
        if level != want or changes:
            out.append(dict(detail=f"CYC after {marks[e['m']]} burst", t=e["t"],
                            level=level, changes=changes[:4]))
    return out


def stuck_closing(rtl, mapping):
    """The owed End-of-Burst transfer keeps the CTI of the held transfer."""
    import re
    return [(r"^(assign nl_t_t0_cti = )([^;]+);$", r"\1((\2 == 3'd7) ? 3'd2 : \2);", 1)]


CASE = dict(name="wishbone_bursts_timeout",
            contracts=["AXI.TIMEOUT.EXACT", "AXI.ERR.READ_ZERO", "WB.BURST.SEQUENCE"],
            configs=[variant("complete_byte_a0"),
                     variant("complete_word_a4", unit="word", ack=4),
                     variant("complete_retry_a5", ack=5, retry=True),
                     variant("complete_clocked", unit="word", clocked=True, cycles=40),
                     variant("report_byte_a0", error_on_expiry=False),
                     variant("report_word_a4", error_on_expiry=False, unit="word", ack=4),
                     variant("complete_exclusive", exclusive=True)],
            oracle=oracle,
            max_cycles=2000000,
            faults=[])
if PARAMS.get("configuration"):
    CASE["configs"] = [c for c in CASE["configs"] if c["label"] == PARAMS["configuration"]]
    if not CASE["configs"]:
        raise ValueError("Unknown configuration: " + PARAMS["configuration"])
