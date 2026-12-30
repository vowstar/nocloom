"""Writes that a wide target merges, behind a W beat that the target does not accept."""

from nlverif import config as nlconfig

ERROR, GOOD, REPORT = 0x0, 0x1000, 0x2000


def timed(name, base, on_expiry, **capacity):
    return dict(name=name, clock_domain="main", protocol="axi4", data_width=64,
                attributes="amba", timeout=dict(cycles=16, on_expiry=on_expiry),
                mappings=[dict(base=hex(base), size="0x1000")], **capacity)


def configuration():
    return dict(
        schema_version=10, name="timeout_merged_write", address_width=16,
        clock_gating=False, reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n")],
        initiators=[dict(name="s0", clock_domain="main", protocol="axi4", data_width=32,
                         id_width=2, len_width=4, max_outstanding=4)],
        # The split and the plain capacity above 16 select the same kind of target port.
        targets=[timed("t0", ERROR, "error", max_outstanding=2,
                       capacity_split=dict(reads=1, writes=1)),
                 dict(name="t1", clock_domain="main", protocol="axi4", data_width=32,
                      max_outstanding=4, attributes="amba",
                      mappings=[dict(base=hex(GOOD), size="0x1000")]),
                 timed("t2", REPORT, "report", max_outstanding=32)],
        connectivity="all", output=dict(backend="verilog", language="verilog_2001"))


CONFIG = configuration()
CASE = dict(name="axi4_timeout_merged_write", contracts=["AXI.TIMEOUT.EXACT"],
            dut=dict(source="cli", config=CONFIG),
            bfms=[dict(name="s0", kind="axi_master", endpoint="initiator:s0"),
                  dict(name="t1", kind="axi_slave", endpoint="target:t1", salt=9),
                  *(dict(name=t, kind="axi_slave", endpoint=f"target:{t}", salt=salt,
                         sideband=("dut", f"target:{t}", "timed_out"))
                    for t, salt in (("t0", 7), ("t2", 5)))],
            model=dict(routes=nlconfig.routes(CONFIG), keeps_decerr=True,
                       targets=nlconfig.targets(CONFIG, error_data_zero=True)),
            # Each seed runs one of the PARTS below on the same build. The faults use the first.
            seeds=[1, 2, 3, 4], negative_runs_all=True, max_cycles=20000,
            faults=[dict(id="answer_lost", op="text", contract="AXI.TIMEOUT.EXACT",
                         subs=[(r"^assign nl_i_s0_bvalid = (.*);$",
                                r"assign nl_i_s0_bvalid = (\1) & "
                                r"!(nl_t_t0_timed_out & nl_i_s0_bid == 2'd2);", 1)],
                         expect=["TAPE.DRAIN_TIMEOUT:FAILED_TARGET_DRAINS"]),
                    dict(id="offered_beat_changes", op="text", contract="AXI.TIMEOUT.EXACT",
                         subs=[(r"^assign nl_t_t0_wdata = (.*);$",
                                r"assign nl_t_t0_wdata = (\1) ^ {64{nl_t_t0_timed_out}};", 1)],
                         expect=["AXI.W.HOLD"])])

# The target port merges the beats of the first and the last shape into one 64-bit word.
# The other shapes need no merging there.
MERGED = dict(offset=0x84, beats=2, burst="wrap")
NARROW = dict(offset=0x84, beats=4, size=1, burst="wrap")
SHAPES = [MERGED, dict(offset=0x80, beats=2, burst="wrap"),
          dict(offset=0x88, beats=4, burst="wrap"), dict(offset=0x80, beats=4),
          NARROW]
# This shape covers two words. The target port merges each half.
TWO_WORDS = dict(offset=0x88, beats=8, size=1, burst="wrap")


def write(t, base, offset, **shape):
    t.write("s0", base + offset, id=1, **shape)


def other_target(t):
    t.write("s0", GOOD + 0x40, beats=2, id=2)
    t.read("s0", GOOD + 0x40, beats=2, id=3)


def after_expiry(t, target, base):
    """Later writes drain while the target holds the first beat, and after it takes it."""
    for offered in (1, 4):
        t.reset(8)
        t.delay(8)
        t.ready(target, "w", "never")
        before = t.snap(target, "w")
        write(t, base, 0x40, beats=offered, resp=2, target="any", late_access=True)
        t.wait(target, "sideband", "==", 1, limit=200, label="TARGET_EXPIRES")
        t.drain(limit=500, label="EXPIRY_ANSWER")
        t.expect_now(target, "wvalid", "==", 1, "BEAT_STILL_OFFERED")
        for taken in (False, True):
            for shape in SHAPES:
                write(t, base, resp=2, target="none", **shape)
                other_target(t)
                t.drain(limit=500, label="FAILED_TARGET_DRAINS")
            if not taken:
                t.expect_now(target, "w", "==", 0, "NO_BEAT_TAKEN", since=before)
                t.expect_now(target, "wvalid", "==", 1, "BEAT_STILL_OFFERED")
                t.ready(target, "w", "always")
                t.wait(target, "w", "==", 1, limit=20, label="LATE_BEAT_TAKEN", since=before)
        t.delay(16)
        t.expect_now(target, "w", "==", 1, "ONLY_THE_OFFERED_BEAT", since=before)


def before_expiry(t, target, base):
    """A beat to merge waits while the target holds WREADY low for less than the timeout.
    The target must receive the bytes of both writes."""
    for shape in (MERGED, NARROW, TWO_WORDS):
        t.reset(8)
        t.delay(8)
        t.ready(target, "w", "never")
        before = t.snap(target, "w")
        write(t, base, 0x40)
        write(t, base, **shape)
        t.wait(target, "wvalid", "==", 1, limit=50, label="BEAT_OFFERED")
        t.delay(8)
        t.expect_now(target, "w", "==", 0, "BEAT_HELD", since=before)
        t.expect_now("s0", "wvalid", "==", 1, "NEXT_BEAT_WAITS")
        t.ready(target, "w", "always")
        t.drain(limit=200, label="BOTH_WRITES_ANSWERED")
        t.expect_now(target, "sideband", "==", 0, "NO_EXPIRY")


def one_write(t, target, base):
    """The first word of one burst expires and the beats of its second word drain."""
    t.reset(8)
    t.delay(8)
    t.ready(target, "w", "never")
    write(t, base, resp=2, target="any", late_access=True, **TWO_WORDS)
    t.wait(target, "sideband", "==", 1, limit=200, label="TARGET_EXPIRES")
    other_target(t)
    t.drain(limit=500, label="ONE_WRITE_DRAINS")


def report_only(t, target, base):
    """The failed target answers no write, and the other target still answers."""
    t.reset(8)
    t.delay(8)
    t.ready(target, "w", "never")
    write(t, base, 0x40, target="any", late_access=True)
    t.wait(target, "sideband", "==", 1, limit=200, label="TARGET_EXPIRES")
    answers, reads = t.snap("s0", "b"), t.snap("s0", "rlast")
    write(t, base, target="none", **MERGED)
    other_target(t)
    t.wait("s0", "b", "==", 1, limit=500, label="OTHER_TARGET_ANSWERS", since=answers)
    t.wait("s0", "rlast", "==", 1, limit=500, label="OTHER_TARGET_ANSWERS", since=reads)
    t.delay(32)
    t.expect_now("s0", "b", "==", 1, "NO_ANSWER_FROM_FAILED_TARGET", since=answers)


PARTS = {1: (after_expiry, ("t0", ERROR)),
         2: (before_expiry, ("t0", ERROR), ("t2", REPORT)),
         3: (one_write, ("t0", ERROR)),
         4: (report_only, ("t2", REPORT))}


def scenario(t, seed):
    part, *targets = PARTS[seed]
    for target, base in targets:
        part(t, target, base)
        t.ready(target, "w", "always")
    t.reset(8)
    t.end()
