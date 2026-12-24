"""Narrow non-modifiable WRAP writes beside reads on separate read and write paths.

With narrow_bursts merge_modifiable, a WRAP that the initiator cuts can leave as one word and then
a packet of several target words. That happens when the WRAP starts in the last word before the
first cut: the container top, a boundary, or the end of a packet limit. Its beats are then no wider
than a target word. Each packet takes one of the initiator's max_outstanding places. Reads to the
same target go out during the write. The write already holds the target's entry, so none of its
later words may wait for a place or for the turn of a read: that read waits for the same entry.

The networks cut for different reasons: a packet limit, a boundary inside the container, a target of
512 bits, a mapping below one page, and small stripes. Four of them have targets that are not AXI4.
Three share the paths by default. Two of these have separate paths on one switch of the initiator,
which is enough for the write to meet the reads. The third has them on the links alone.
"""

from nlverif import config as nlconfig

KINDS = {"axi4": ("axi_slave", {}), "axi3": ("axi_slave", {}),
         "axi4_lite": ("axi_slave", dict(lite=True)),
         "apb4": ("apb_slave", dict(dialect=4)), "ahb_lite": ("ahb_slave", {})}


def topology(separate):
    """Two switches in each direction. Only the named switches and links have separate paths."""
    def graph(first, last, link, entries, exits):
        paths = {name: dict(read_write="separate") for name in separate}
        return dict(nodes=[dict(name=name, **paths.get(name, {})) for name in (first, last)],
                    links=[{"from": first, "to": last, **paths.get(link, {})}],
                    entries=[dict(endpoint=entries, node=first)],
                    exits=[dict(endpoint=exits, node=last)])
    return dict(request=graph("q0", "q1", "request_link", "s0", "t0"),
                response=graph("r1", "r0", "response_link", "t0", "s0"))


def network(width, target, slots=2, entries=1, protocol="axi4", size=0x1000, stripe=0,
            separate=(), **limit):
    names = ["t0", "t1"] if stripe else ["t0"]
    full = dict(id_width=5, len_width=4 if protocol == "axi3" else 8, max_outstanding=entries)
    targets = [dict(name=name, clock_domain="main", protocol=protocol, data_width=target,
                    attributes="amba", **(full if protocol in ("axi4", "axi3") else {}))
               for name in names]
    cfg = dict(
        schema_version=10, name="separate_narrow_wrap", address_width=16, clock_gating=False,
        read_write="separate", reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n")],
        initiators=[dict(name="s0", clock_domain="main", protocol="axi4", data_width=width,
                         id_width=2, len_width=8, max_outstanding=slots,
                         narrow_bursts="merge_modifiable")],
        targets=targets, connectivity="all",
        output=dict(backend="verilog", language="verilog_2001"))
    if separate:
        cfg.update(read_write="shared", topology=topology(separate))
    if stripe:
        cfg["address_stripes"] = [dict(name="ram", base="0x1000", size="0x1000",
                                       stripe_bytes=stripe,
                                       members=[dict(target=name) for name in names])]
        routes = {"s0": [(names[n % 2], 0x1000 + stripe * n, stripe, stripe * (n // 2))
                         for n in range(0x1000 // stripe)]}
    else:
        targets[0]["mappings"] = [dict(base="0x1000", size=hex(size))]
        routes = nlconfig.routes(cfg)
    if limit:
        cfg["transport"] = dict(packet_limits=[dict(source="s0", target="t0", **limit)])
    kind, options = KINDS[protocol]
    cause = [f"{name[:3]}{value}" for name, value in limit.items()]
    cause += list(separate)
    cause += [f"map{size}"] * (size < 0x1000) + [f"stripe{stripe}"] * bool(stripe)
    return dict(label="_".join(map(str, (width, target, protocol, slots, entries, *cause))),
                dut=dict(source="cli", config=cfg),
                bfms=[dict(name="s0", kind="axi_master", endpoint="initiator:s0")] +
                     [dict(name=name, kind=kind, endpoint="target:" + name, salt=7, **options)
                      for name in names],
                model=dict(routes=routes,
                           targets=nlconfig.targets(cfg, error_data_zero=True)))


# The cycles between write data beats. Without the fix, every start that stops at 3 or 12 cycles
# also stops at 0, so the short test uses 0 alone.
GAPS = [int(gap) for gap in str(PARAMS.get("gaps", "0")).split("+")]
CASE = dict(name="separate_narrow_wrap", contracts=["AXI.PATHS.SEPARATE"],
            configs=[network(256, 128, slots, entries, max_bytes=256)
                     for slots, entries in ((1, 1), (2, 1), (4, 1), (4, 2))] +
                    [network(64, 32, max_bytes=32), network(128, 128, max_bytes=128),
                     network(256, 128, max_bytes=32), network(256, 128, boundary_bytes=64),
                     network(256, 512), network(256, 128, size=0x800),
                     network(256, 128, stripe=256),
                     network(64, 32, protocol="axi3", max_bytes=16),
                     network(64, 32, protocol="ahb_lite", boundary_bytes=32),
                     network(64, 32, protocol="apb4", boundary_bytes=32),
                     network(64, 32, protocol="axi4_lite", boundary_bytes=32)] +
                    [network(256, 128, separate=names, boundary_bytes=64)
                     for names in (["q0"], ["r0"], ["request_link", "response_link"])],
            max_cycles=400000)


def scenario(t, seed):
    half = (t.bfms["s0"]["data_bits"] // 8).bit_length() - 2
    t.reset(8)
    t.delay(8)
    for gap in GAPS:
        t.set("s0", "w_gap", gap)
        for beats in (4, 8, 16):
            for start in reversed(range(beats)):
                for n in range(2):
                    size = half - n  # beats of a half and a quarter word
                    t.write("s0", 0x1000 + 0x200 * n + (start << size), beats=beats, size=size,
                            burst="wrap", id=n, cache=0)
                    for k in range(4):
                        t.read("s0", 0x1400 + 0x100 * k, beats=4, burst="incr", id=k, cache=2)
                t.drain(limit=20000, label="NARROW_WRAP")
    t.end()
