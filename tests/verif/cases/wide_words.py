"""Transaction checks over 64-byte and 128-byte transport words.

A 2 by 2 graph carries nodes of 128, 128, 64 and 32 bytes with 1024-bit, 512-bit
and 32-bit AXI initiators and targets (plus a 32-bit APB4 target on the 32-byte
node where supported). Modes select shared paths ('matrix'), separate read and
write paths ('separate'), mixed shared/separate links ('mixed'), link parity
('parity'), clock crossings with a half-rate pipe on a 128-byte link
('crossings_137' and 'crossings_250'), and AXI3 on the 128-byte nodes ('axi3').
"""

import random

from nlverif import config as nlconfig

MODES = (
    "matrix",
    "separate",
    "mixed",
    "parity",
    "crossings_137",
    "crossings_250",
    "axi3",
    "axi5_offpath",
)
PARAMS = globals().get("PARAMS", {})
MODE = PARAMS.get("mode", "matrix")
if MODE not in MODES:
    raise ValueError(f"unknown wide_words mode {MODE}")

IS_CROSSINGS = MODE in ("crossings_137", "crossings_250")
IS_AXI3 = MODE == "axi3"
IS_AXI5_OFFPATH = MODE == "axi5_offpath"
HAS_APB = not IS_AXI3 and not IS_AXI5_OFFPATH

if IS_AXI5_OFFPATH:
    WINDOWS = {
        "t1024": (0x00000, 0x10000),
        "t5_256": (0x10000, 0x10000),
        "t32": (0x20000, 0x10000),
    }
else:
    WINDOWS = {
        "t1024": (0x00000, 0x10000),
        "t512": (0x10000, 0x10000),
        "t32": (0x20000, 0x10000),
    }
    if HAS_APB:
        WINDOWS["t_apb"] = (0x30000, 0x1000)

MISS_ADDR = 0x80000


def _node_domain(name):
    if not IS_CROSSINGS:
        return "main"
    if name == "n00":
        return "main"
    if name == "n10":
        return "half"
    return "peer"


def _endpoint_domain(name):
    if not IS_CROSSINGS:
        return "main"
    if name in ("s1024", "s512", "t512"):
        return "main"
    return "peer"


def build_config():
    if IS_AXI5_OFFPATH:
        return {
            "schema_version": 10,
            "name": "wide_words_axi5_offpath",
            "address_width": 20,
            "reset_ports": [{"name": "reset_n"}],
            "test_ports": [{"name": "test"}],
            "clock_domains": [
                {"name": "main", "clock_port": "clk_main", "reset_port": "reset_n",
                 "test_port": "test"}
            ],
            "initiators": [
                {"name": "s1024", "clock_domain": "main", "protocol": "axi4",
                 "data_width": 1024, "id_width": 2, "len_width": 8, "max_outstanding": 4},
                {"name": "s5_256", "clock_domain": "main", "protocol": "axi5",
                 "data_width": 256, "id_width": 2, "len_width": 8, "max_outstanding": 4},
            ],
            "targets": [
                {"name": "t1024", "clock_domain": "main", "protocol": "axi4",
                 "data_width": 1024, "len_width": 8, "max_outstanding": 4, "attributes": "amba",
                 "mappings": [{"base": "0x0", "size": "0x10000"}]},
                {"name": "t5_256", "clock_domain": "main", "protocol": "axi5",
                 "data_width": 256, "len_width": 8, "max_outstanding": 4, "attributes": "amba",
                 "mappings": [{"base": "0x10000", "size": "0x10000"}]},
                {"name": "t32", "clock_domain": "main", "protocol": "axi4",
                 "data_width": 32, "len_width": 8, "max_outstanding": 4, "attributes": "amba",
                 "mappings": [{"base": "0x20000", "size": "0x10000"}]},
            ],
            "connectivity": {
                "s1024": ["t1024", "t32"],
                "s5_256": ["t5_256", "t32"],
            },
            "topology": {
                "request": {
                    "nodes": [
                        {"name": "n_wide", "clock_domain": "main", "transport_word_bytes": 128},
                        {"name": "n_narrow", "clock_domain": "main", "transport_word_bytes": 32},
                    ],
                    "links": [{"from": "n_wide", "to": "n_narrow"}],
                    "entries": [
                        {"endpoint": "s1024", "node": "n_wide"},
                        {"endpoint": "s5_256", "node": "n_narrow"},
                    ],
                    "exits": [
                        {"endpoint": "t1024", "node": "n_wide"},
                        {"endpoint": "t5_256", "node": "n_narrow"},
                        {"endpoint": "t32", "node": "n_narrow"},
                    ],
                },
                "response": "mirror",
                "routes": [
                    {"initiator": "s1024", "target": "t1024",
                     "request": ["n_wide"], "response": ["n_wide"]},
                    {"initiator": "s1024", "target": "t32",
                     "request": ["n_wide", "n_narrow"], "response": ["n_narrow", "n_wide"]},
                    {"initiator": "s5_256", "target": "t5_256",
                     "request": ["n_narrow"], "response": ["n_narrow"]},
                    {"initiator": "s5_256", "target": "t32",
                     "request": ["n_narrow"], "response": ["n_narrow"]},
                ],
            },
            "output": {"backend": "verilog", "language": "verilog_2001"},
        }
    peer_ps = 13700 if MODE == "crossings_137" else 4000
    cfg = {
        "schema_version": 10,
        "name": "wide_words_" + MODE,
        "address_width": 20,
        "reset_ports": [{"name": "reset_n"}],
        "test_ports": [{"name": "test"}],
        "connectivity": "all",
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }
    if IS_CROSSINGS:
        cfg["clock_roots"] = [
            {"name": "r_main", "clock_port": "clk_main", "period_ps": 10000},
            {"name": "r_peer", "clock_port": "clk_peer", "period_ps": peer_ps},
        ]
        cfg["clock_domains"] = [
            {"name": "main", "clock_port": "clk_main", "reset_port": "reset_n",
             "test_port": "test", "clock_root": "r_main", "period_ps": 10000},
            {"name": "half", "clock_port": "clk_main", "reset_port": "reset_n",
             "test_port": "test", "clock_root": "r_main", "edge_parent": "main",
             "ratio": 2, "period_ps": 20000},
            {"name": "peer", "clock_port": "clk_peer", "reset_port": "reset_n",
             "test_port": "test", "clock_root": "r_peer", "period_ps": peer_ps},
        ]
        cfg["clock_crossings"] = [
            {"from_domain": "main", "to_domain": "half", "kind": "related"},
            {"from_domain": "half", "to_domain": "main", "kind": "related"},
        ]
    else:
        dom = {"name": "main", "clock_port": "clk_main", "reset_port": "reset_n",
               "test_port": "test"}
        if MODE == "parity":
            dom["parity_error_port"] = "parity_main"
        cfg["clock_domains"] = [dom]

    if MODE == "separate":
        cfg["read_write"] = "separate"

    proto_wide = "axi3" if IS_AXI3 else "axi4"
    len_wide = 4 if IS_AXI3 else 8
    cfg["initiators"] = [
        {"name": "s1024", "clock_domain": _endpoint_domain("s1024"), "protocol": proto_wide,
         "data_width": 1024, "id_width": 2, "len_width": len_wide, "max_outstanding": 4},
        {"name": "s512", "clock_domain": _endpoint_domain("s512"), "protocol": "axi4",
         "data_width": 512, "id_width": 2, "len_width": 8, "max_outstanding": 4},
        {"name": "s32", "clock_domain": _endpoint_domain("s32"), "protocol": "axi4",
         "data_width": 32, "id_width": 2, "len_width": 8, "max_outstanding": 4},
    ]
    cfg["targets"] = [
        {"name": "t1024", "clock_domain": _endpoint_domain("t1024"), "protocol": proto_wide,
         "data_width": 1024, "len_width": len_wide, "max_outstanding": 4, "attributes": "amba",
         "mappings": [{"base": "0x0", "size": "0x10000"}]},
        {"name": "t512", "clock_domain": _endpoint_domain("t512"), "protocol": "axi4",
         "data_width": 512, "len_width": 8, "max_outstanding": 4, "attributes": "amba",
         "mappings": [{"base": "0x10000", "size": "0x10000"}]},
        {"name": "t32", "clock_domain": _endpoint_domain("t32"), "protocol": "axi4",
         "data_width": 32, "len_width": 8, "max_outstanding": 4, "attributes": "amba",
         "mappings": [{"base": "0x20000", "size": "0x10000"}]},
    ]
    if HAS_APB:
        cfg["targets"].append(
            {"name": "t_apb", "clock_domain": _endpoint_domain("t_apb"), "protocol": "apb4",
             "data_width": 32, "attributes": "amba",
             "mappings": [{"base": "0x30000", "size": "0x1000"}]}
        )

    transport = {
        "packet_limits": [
            {"source": "s1024", "target": "t1024", "max_bytes": 256, "boundary_bytes": 256},
            {"source": "s512", "target": "t32", "max_bytes": 128, "boundary_bytes": 128},
            {"source": "s32", "target": "t32", "max_bytes": 32, "boundary_bytes": 32},
        ],
    }
    if MODE == "parity":
        transport["link_parity"] = {"header": True, "payload": True}
    cfg["transport"] = transport

    nodes = [
        {"name": "n00", "clock_domain": _node_domain("n00"), "transport_word_bytes": 128},
        {"name": "n01", "clock_domain": _node_domain("n01"), "transport_word_bytes": 128},
        {"name": "n10", "clock_domain": _node_domain("n10"), "transport_word_bytes": 64},
        {"name": "n11", "clock_domain": _node_domain("n11"), "transport_word_bytes": 32},
    ]
    links = [
        {"from": "n00", "to": "n01"},
        {"from": "n00", "to": "n10"},
        {"from": "n01", "to": "n11"},
        {"from": "n10", "to": "n11"},
        {"from": "n11", "to": "n01"},
        {"from": "n11", "to": "n10"},
        {"from": "n10", "to": "n01"},
    ]
    if MODE == "mixed":
        nodes[0]["read_write"] = "separate"
        nodes[1]["read_write"] = "separate"
        links[0]["read_write"] = "separate"
    if IS_CROSSINGS:
        links[0]["pipeline"] = {"slice": "half"}

    exits = [
        {"endpoint": "t1024", "node": "n01"},
        {"endpoint": "t512", "node": "n10"},
        {"endpoint": "t32", "node": "n11"},
    ]
    if HAS_APB:
        exits.append({"endpoint": "t_apb", "node": "n11"})

    # Route s1024 -> t1024 responses through the 64-byte node n10 (n01 -> n10 -> n00) so
    # 128-byte read runs exercise the 128-to-64 response serializer and 64-to-128 assembler.
    routes = [
        {"initiator": "s1024", "target": "t1024",
         "request": ["n00", "n01"], "response": ["n01", "n10", "n00"]},
        {"initiator": "s1024", "target": "t512",
         "request": ["n00", "n10"], "response": ["n10", "n00"]},
        {"initiator": "s1024", "target": "t32",
         "request": ["n00", "n01", "n11"], "response": ["n11", "n01", "n00"]},
        {"initiator": "s512", "target": "t1024",
         "request": ["n10", "n01"], "response": ["n01", "n10"]},
        {"initiator": "s512", "target": "t512",
         "request": ["n10"], "response": ["n10"]},
        {"initiator": "s512", "target": "t32",
         "request": ["n10", "n11"], "response": ["n11", "n10"]},
        {"initiator": "s32", "target": "t1024",
         "request": ["n11", "n01"], "response": ["n01", "n11"]},
        {"initiator": "s32", "target": "t512",
         "request": ["n11", "n10"], "response": ["n10", "n11"]},
        {"initiator": "s32", "target": "t32",
         "request": ["n11"], "response": ["n11"]},
    ]
    if HAS_APB:
        routes += [
            {"initiator": "s1024", "target": "t_apb",
             "request": ["n00", "n01", "n11"], "response": ["n11", "n01", "n00"]},
            {"initiator": "s512", "target": "t_apb",
             "request": ["n10", "n11"], "response": ["n11", "n10"]},
            {"initiator": "s32", "target": "t_apb",
             "request": ["n11"], "response": ["n11"]},
        ]

    cfg["topology"] = {
        "request": {
            "nodes": nodes,
            "links": links,
            "entries": [
                {"endpoint": "s1024", "node": "n00"},
                {"endpoint": "s512", "node": "n10"},
                {"endpoint": "s32", "node": "n11"},
            ],
            "exits": exits,
        },
        "response": "mirror",
        "routes": routes,
    }
    return cfg


CONFIG = build_config()


def _parity_probes(mapping):
    nets = []
    for dom in mapping["network"]["link_parity"]["domains"]:
        net = "nl_internal_v" + dom["error"].removeprefix("value/")
        nets.append([dom["port"], net, 1])
    return [{"name": "parity", "kind": "parity_port", "clock": "main", "nets": nets}]


def _parity_oracle(_checker, events, _sources, _targets):
    errors = []
    seen = 0
    for event in events:
        if event.get("k") == "pr":
            seen += 1
            if int(event["x"], 16) != 0:
                errors.append(dict(detail="unexpected parity_main assertion", event=event))
                break
    if seen == 0:
        errors.append(dict(detail="no parity_main probe samples observed"))
    return errors


def _contracts():
    items = [
        "AXI.ROUTE.LOCAL_OFFSET",
        "AXI.WIDTH.ENDPOINT",
        "AXI.MERGE.SEVERITY",
        "AXI.ERR.UNMAPPED_DECERR",
        "AXI.ERR.READ_ZERO",
        "AXI.W.UNSTROBED_ZERO",
    ]
    if HAS_APB:
        items.append("APB.TARGET.ACCESS")
    if MODE in ("separate", "mixed"):
        items.append("AXI.PATHS.SEPARATE")
    if IS_CROSSINGS:
        items += ["AXI.CDC.CROSSING", "AXI.PIPE.SLOTS"]
    if IS_AXI3:
        items.append("AXI.OUTLET.FRAMING")
    return items


def _bfm_clock(name):
    dom = _endpoint_domain(name)
    # Both 'main' and 'half' share the physical input pin clk_main, which the
    # map attaches to endpoint 'domain:half' (so the bench net is clk_half).
    if IS_CROSSINGS and dom == "main":
        return "half"
    return dom


def _clocks():
    if MODE == "crossings_137":
        return {"half": 10.0, "peer": 13.7}
    if MODE == "crossings_250":
        return {"half": 10.0, "peer": 4.0}
    return {}


if IS_AXI5_OFFPATH:
    BFMS = [
        dict(name="s1024", kind="axi_master", endpoint="initiator:s1024", clock="main"),
        dict(name="s5_256", kind="axi_master", endpoint="initiator:s5_256", clock="main"),
        dict(name="t1024", kind="axi_slave", endpoint="target:t1024", salt=1, clock="main"),
        dict(name="t5_256", kind="axi_slave", endpoint="target:t5_256", salt=2, clock="main"),
        dict(name="t32", kind="axi_slave", endpoint="target:t32", salt=3, clock="main"),
    ]
else:
    BFMS = [
        dict(name="s1024", kind="axi_master", endpoint="initiator:s1024",
             clock=_bfm_clock("s1024")),
        dict(name="s512", kind="axi_master", endpoint="initiator:s512",
             clock=_bfm_clock("s512")),
        dict(name="s32", kind="axi_master", endpoint="initiator:s32",
             clock=_bfm_clock("s32")),
        dict(name="t1024", kind="axi_slave", endpoint="target:t1024", salt=1,
             clock=_bfm_clock("t1024")),
        dict(name="t512", kind="axi_slave", endpoint="target:t512", salt=2,
             clock=_bfm_clock("t512")),
        dict(name="t32", kind="axi_slave", endpoint="target:t32", salt=3,
             clock=_bfm_clock("t32")),
    ]
    if HAS_APB:
        BFMS.append(
            dict(name="t_apb", kind="apb_slave", endpoint="target:t_apb", dialect=4, salt=4,
                 clock=_bfm_clock("t_apb"))
        )

def _model_config(cfg):
    if not IS_AXI5_OFFPATH:
        return cfg
    # The behavioral model covers the channels and fields shared with AXI4.
    out = dict(cfg)
    out["initiators"] = [
        dict(ep, protocol="axi4") if ep["protocol"] == "axi5" else ep for ep in cfg["initiators"]
    ]
    out["targets"] = [
        dict(ep, protocol="axi4") if ep["protocol"] == "axi5" else ep for ep in cfg["targets"]
    ]
    return out


_MODEL_CONFIG = _model_config(CONFIG)

CASE = dict(
    name=f"wide_words_{MODE}",
    contracts=_contracts(),
    dut=dict(source="cli", config=CONFIG),
    bfms=BFMS,
    clocks=_clocks(),
    main_clock="half" if IS_CROSSINGS else "main",
    model=dict(
        routes=nlconfig.routes(_MODEL_CONFIG),
        keeps_decerr=True,
        targets=nlconfig.targets(_MODEL_CONFIG, cache="amba", prot=True, error_data_zero=True),
    ),
    max_cycles=300000,
    run_timeout=600,
    faults=[],
)
if MODE == "parity":
    CASE["map_probes"] = dict(groups=_parity_probes)
    CASE["oracle"] = _parity_oracle


def _size_of(name):
    return {"s1024": 7, "s512": 6, "s5_256": 5, "s32": 2}[name]


def _axi5_offpath_scenario(t, seed):
    for s in ("s1024", "s5_256"):
        t.set(s, "seed", seed + _size_of(s) * 17)
        t.ready(s, "b", "random", 75)
        t.ready(s, "r", "random", 75)
    for k, target in enumerate(("t1024", "t5_256", "t32")):
        t.set(target, "seed", seed + 101 + k)
        t.ready(target, "aw", "random", 75)
        t.ready(target, "w", "random", 75)
        t.ready(target, "ar", "random", 75)
        t.set(target, "r_rate", 75)
    t.reset(8)
    t.delay(16)
    # Concurrent 1024-bit AXI4 over 128-byte node and 256-bit (32-byte) AXI5 over 32-byte node.
    for rid in range(4):
        t.write("s1024", WINDOWS["t1024"][0] + rid * 0x400, beats=4 if rid == 0 else 2, size=7,
                burst="incr", id=rid, cache=3, strobe="sparse" if rid == 1 else "full")
        t.read("s1024", WINDOWS["t1024"][0] + rid * 0x400, beats=4 if rid == 0 else 2, size=7,
               burst="incr", id=rid, cache=3)
        t.write("s1024", WINDOWS["t32"][0] + rid * 0x200, beats=2, size=5,
                burst="incr", id=rid, cache=3)
        t.read("s1024", WINDOWS["t32"][0] + rid * 0x200, beats=2, size=5,
               burst="incr", id=rid, cache=3)
        t.write("s5_256", WINDOWS["t5_256"][0] + rid * 0x200, beats=4 if rid == 0 else 2, size=5,
                burst="incr", id=rid, cache=3, strobe="sparse" if rid == 1 else "full")
        t.read("s5_256", WINDOWS["t5_256"][0] + rid * 0x200, beats=4 if rid == 0 else 2, size=5,
               burst="incr", id=rid, cache=3)
        t.write("s5_256", WINDOWS["t32"][0] + 0x1000 + rid * 0x100, beats=2, size=2,
                burst="incr", id=rid, cache=3)
        t.read("s5_256", WINDOWS["t32"][0] + 0x1000 + rid * 0x100, beats=2, size=2,
               burst="incr", id=rid, cache=3)
    t.drain(limit=80000, label="AXI5_OFFPATH_TRAFFIC")
    # Unaligned and WRAP on the 32-byte AXI5 pair plus SLVERR and unmapped DECERR.
    t.write("s5_256", WINDOWS["t5_256"][0] + 0x4000 + 13, beats=4, size=3, burst="incr", id=1, cache=3)
    t.read("s5_256", WINDOWS["t5_256"][0] + 0x4000 + 13, beats=4, size=3, burst="incr", id=1, cache=3)
    t.write("s5_256", WINDOWS["t5_256"][0] + 0x5020, beats=4, size=5, burst="wrap", id=2, cache=3)
    t.read("s5_256", WINDOWS["t5_256"][0] + 0x5020, beats=4, size=5, burst="wrap", id=2, cache=3)
    t.drain(limit=40000, label="AXI5_OFFPATH_WRAP")
    t.set("t5_256", "err_addr", 0x6020)
    t.set("t5_256", "err_on", 1)
    t.write("s5_256", WINDOWS["t5_256"][0] + 0x6000, beats=3, size=5, burst="incr", id=3, cache=3)
    t.read("s5_256", WINDOWS["t5_256"][0] + 0x6000, beats=3, size=5, burst="incr", id=3, cache=3)
    t.drain(limit=40000, label="AXI5_OFFPATH_SLVERR")
    t.set("t5_256", "err_on", 0)
    t.write("s5_256", MISS_ADDR, beats=2, size=5, burst="incr", id=0, cache=3)
    t.read("s5_256", MISS_ADDR, beats=2, size=5, burst="incr", id=0, cache=3)
    t.drain(limit=40000, label="AXI5_OFFPATH_DECERR")
    t.end()


def scenario(t, seed):
    if IS_AXI5_OFFPATH:
        _axi5_offpath_scenario(t, seed)
        return
    rng = random.Random(seed)
    sources = ("s1024", "s512", "s32")
    axi_targets = ("t1024", "t512", "t32")

    for s in sources:
        t.set(s, "seed", seed + _size_of(s) * 17)
        t.ready(s, "b", "random", 70)
        t.ready(s, "r", "random", 70)
    for k, target in enumerate(axi_targets):
        t.set(target, "seed", seed + 101 + k)
        t.ready(target, "aw", "random", 70)
        t.ready(target, "w", "random", 75)
        t.ready(target, "ar", "random", 70)
        t.set(target, "r_rate", 75)
    if HAS_APB:
        t.set("t_apb", "wait", 1)

    t.reset(8)
    t.delay(16)

    # 1. Every ratio in both directions with packet cuts and 4 IDs per initiator in flight.
    for s_idx, s in enumerate(sources):
        full_sz = _size_of(s)
        for t_idx, target in enumerate(axi_targets):
            base = WINDOWS[target][0] + s_idx * 0x2000 + t_idx * 0x400
            # Multi-beat full-width INCR crossing pair packet limits where configured.
            beats = 4 if s != "s32" else (12 if IS_AXI3 else 20)
            for rid in range(4):
                addr = base + rid * 0x400 if s != "s32" else base + rid * 0x100
                t.write(s, addr, beats=beats if rid == 0 else 2, size=full_sz,
                        burst="incr", id=rid, cache=3, strobe="sparse" if rid == 1 else "full")
                t.read(s, addr, beats=beats if rid == 0 else 2, size=full_sz,
                       burst="incr", id=rid, cache=3)
    t.drain(limit=120000, label="MATRIX_ALL_RATIOS")

    # 2. Narrow bursts and unaligned INCR across wide/narrow ratios.
    unaligned_ops = [
        ("s1024", "t1024", 0x04000 + 37, 2, 5),
        ("s1024", "t512", 0x14000 + 68, 4, 4),
        ("s1024", "t32", 0x24000 + 13, 3, 2),
        ("s512", "t1024", 0x04800 + 20, 3, 4),
        ("s512", "t32", 0x24800 + 19, 2, 3),
        ("s32", "t1024", 0x04c00 + 5, 1, 6),
        ("s32", "t512", 0x14c00 + 3, 0, 5),
    ]
    for idx, (s, target, addr, sz, beats) in enumerate(unaligned_ops):
        t.write(s, addr, beats=beats, size=sz, burst="incr", id=idx % 4, cache=3)
        t.read(s, addr, beats=beats, size=sz, burst="incr", id=idx % 4, cache=3)
    t.drain(limit=80000, label="NARROW_UNALIGNED")

    # 3. WRAP bursts of 2, 4, 8 and 16 beats across the ratios.
    wrap_pairs = [
        ("s1024", "t1024", 0x05000, 7, 2, 128),
        ("s1024", "t512", 0x15000, 6, 4, 64),
        ("s1024", "t32", 0x25000, 4, 8, 48),
        ("s512", "t1024", 0x06000, 5, 4, 32),
        ("s512", "t512", 0x16000, 6, 8, 192),
        ("s32", "t1024", 0x07000, 2, 16, 20),
        ("s32", "t512", 0x17000, 2, 8, 12),
    ]
    for idx, (s, target, base, sz, beats, offset) in enumerate(wrap_pairs):
        t.write(s, base + offset, beats=beats, size=sz, burst="wrap", id=idx % 4, cache=3)
        t.read(s, base + offset, beats=beats, size=sz, burst="wrap", id=idx % 4, cache=3)
    t.drain(limit=80000, label="WRAP_BURSTS")

    # 4. Non-AXI target on the 32-byte node reached from 1024-bit, 512-bit and 32-bit sources.
    if HAS_APB:
        for idx, s in enumerate(sources):
            addr = WINDOWS["t_apb"][0] + idx * 0x40
            t.write(s, addr, beats=2, size=2, burst="incr", id=idx, cache=0)
            t.read(s, addr, beats=2, size=2, burst="incr", id=idx, cache=0)
        t.drain(limit=40000, label="APB_ON_NARROW_NODE")

    # 5. Mid-burst SLVERR on wide and narrow targets plus unmapped DECERR.
    for target, err_local, s, sz, beats in (
        ("t1024", 0x8080, "s1024", 7, 3),
        ("t512", 0x8040, "s512", 6, 3),
        ("t32", 0x8004, "s1024", 5, 2),
    ):
        base = WINDOWS[target][0]
        t.set(target, "err_addr", err_local)
        t.set(target, "err_on", 1)
        t.write(s, base + 0x8000, beats=beats, size=sz, burst="incr", id=1, cache=3)
        t.read(s, base + 0x8000, beats=beats, size=sz, burst="incr", id=2, cache=3)
        t.drain(limit=40000, label=f"MID_SLVERR_{target}")
        t.set(target, "err_on", 0)

    for idx, s in enumerate(sources):
        sz = _size_of(s)
        addr = MISS_ADDR + idx * 0x400
        t.write(s, addr, beats=2, size=sz, burst="incr", id=idx, cache=3)
        t.read(s, addr, beats=2, size=sz, burst="incr", id=idx, cache=3)
    t.drain(limit=40000, label="UNMAPPED_DECERR")

    # Random mixed burst finish to stress concurrent multi-ID arbitration across widths.
    for k in range(6):
        s = sources[k % len(sources)]
        target = axi_targets[(k + 1) % len(axi_targets)]
        max_sz = _size_of(s)
        sz = rng.choice([2, min(4, max_sz), max_sz])
        beats = rng.choice([1, 2, 4])
        addr = WINDOWS[target][0] + 0x9000 + k * 0x200
        t.write(s, addr, beats=beats, size=sz, burst="incr", id=k % 4, cache=3)
        t.read(s, addr, beats=beats, size=sz, burst="incr", id=k % 4, cache=3)
    t.drain(limit=60000, label="RANDOM_STRESS")
    t.end()
