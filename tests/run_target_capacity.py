#!/usr/bin/env python3
"""Simulation checks for large AXI4 and AXI3 target capacities and split pools."""

import argparse
import json
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import sim_engine


CASES = {
    "k32_shared": dict(
        k=32, data_bits=512, src_bits=512, src_k=64, protocol="axi4",
        split=None, id_width=None, id_policy=None, timeout=None,
        async_cdc=False, separate=False, mode="boundary_standard",
    ),
    "k32_split": dict(
        k=32, data_bits=512, src_bits=512, src_k=64, protocol="axi4",
        split=(20, 12), id_width=None, id_policy=None, timeout=None,
        async_cdc=False, separate=False, mode="split",
    ),
    "local_fairness": dict(
        k=32, data_bits=32, src_bits=32, src_k=32, protocol="axi4",
        split=None, id_width=None, id_policy=None, timeout=16,
        async_cdc=False, separate=False, mode="local_fairness",
    ),
    "k64_shared": dict(
        k=64, data_bits=512, src_bits=512, src_k=64, protocol="axi4",
        split=None, id_width=None, id_policy=None, timeout=None,
        async_cdc=False, separate=False, mode="standard",
    ),
    "k64_split": dict(
        k=64, data_bits=512, src_bits=512, src_k=64, protocol="axi4",
        split=(40, 24), id_width=None, id_policy=None, timeout=None,
        async_cdc=False, separate=False, mode="split",
    ),
    "k128_shared": dict(
        k=128, data_bits=512, src_bits=512, src_k=64, protocol="axi4",
        split=None, id_width=None, id_policy=None, timeout=None,
        async_cdc=False, separate=False, mode="standard",
    ),
    "k128_split": dict(
        k=128, data_bits=512, src_bits=512, src_k=64, protocol="axi4",
        split=(64, 64), id_width=None, id_policy=None, timeout=None,
        async_cdc=False, separate=False, mode="split",
    ),
    "folded_ids": dict(
        k=32, data_bits=512, src_bits=512, src_k=64, protocol="axi4",
        split=None, id_width=2, id_policy="folded", timeout=None,
        async_cdc=False, separate=False, mode="folded",
    ),
    "pooled_ids": dict(
        k=64, data_bits=512, src_bits=512, src_k=64, protocol="axi4",
        split=None, id_width=3, id_policy="pooled", timeout=None,
        async_cdc=False, separate=False, mode="pooled",
    ),
    "timeout_error": dict(
        k=32, data_bits=512, src_bits=512, src_k=32, protocol="axi4",
        split=None, id_width=None, id_policy=None, timeout=260,
        async_cdc=False, separate=False, mode="timeout",
    ),
    "async_cdc": dict(
        k=32, data_bits=512, src_bits=512, src_k=64, protocol="axi4",
        split=None, id_width=None, id_policy=None, timeout=None,
        async_cdc=True, separate=False, mode="standard",
    ),
    "axi3_k64": dict(
        k=64, data_bits=512, src_bits=512, src_k=64, protocol="axi3",
        split=None, id_width=None, id_policy=None, timeout=None,
        async_cdc=False, separate=False, mode="standard",
    ),
    "merge_k64": dict(
        k=64, data_bits=1024, src_bits=256, src_k=64, protocol="axi4",
        split=None, id_width=None, id_policy=None, timeout=None,
        async_cdc=False, separate=False, mode="merge",
    ),
    "separate_k128_shared": dict(
        k=128, data_bits=512, src_bits=512, src_k=64, protocol="axi4",
        split=None, id_width=None, id_policy=None, timeout=None,
        async_cdc=False, separate=True, mode="separate_turn",
    ),
    "separate_k128_split": dict(
        k=128, data_bits=512, src_bits=512, src_k=64, protocol="axi4",
        split=(64, 64), id_width=None, id_policy=None, timeout=None,
        async_cdc=False, separate=True, mode="split",
    ),
    "extended_edge": dict(
        k=32, data_bits=64, src_bits=64, src_k=32, protocol="axi4",
        split=None, id_width=None, id_policy=None, timeout=None,
        async_cdc=False, separate=False, mode="extended_edge",
    ),
}


def num_sources(spec):
    if spec["separate"] and spec["mode"] == "split":
        return 4 if spec["k"] >= 128 else 2
    return 3 if spec["k"] >= 128 else 2


def build_config(name, spec):
    """Build the YAML definition dict for one simulation case."""
    domains = [{"name": "main", "clock_port": "clk_main", "reset_port": "reset_n", "test_port": "test"}]
    crossings = []
    target_domain = "main"
    if spec["async_cdc"]:
        domains.append({"name": "mem", "clock_port": "clk_mem", "reset_port": "reset_n", "test_port": "test"})
        crossings.append({"from_domain": "main", "to_domain": "mem", "depth": 8, "synchronizer_stages": 2})
        crossings.append({"from_domain": "mem", "to_domain": "main", "depth": 8, "synchronizer_stages": 2})
        target_domain = "mem"
    len_w = 4 if spec["protocol"] == "axi3" else 8
    target = {
        "name": "t0",
        "clock_domain": target_domain,
        "protocol": spec["protocol"],
        "data_width": spec["data_bits"],
        "attributes": "amba",
        "len_width": len_w,
        "max_outstanding": spec["k"],
        "mappings": [{"base": "0x0", "size": "0x1000000"}],
    }
    if spec["id_width"] is not None:
        target["id_width"] = spec["id_width"]
    if spec["id_policy"] is not None:
        target["id_policy"] = spec["id_policy"]
    if spec["split"] is not None:
        target["capacity_split"] = {"reads": spec["split"][0], "writes": spec["split"][1]}
    if spec["timeout"] is not None:
        target["timeout"] = {"cycles": spec["timeout"], "on_expiry": "error"}
    initiators = [
        {
            "name": f"s{s}",
            "clock_domain": "main",
            "protocol": "axi4",
            "data_width": spec["src_bits"],
            "id_width": 4,
            "len_width": 8,
            "max_outstanding": spec["src_k"],
        }
        for s in range(num_sources(spec))
    ]
    cfg = {
        "schema_version": 10,
        "name": f"cap_{name}",
        "address_width": 32,
        "arbitration": {"policy": "round_robin"},
        "reset_ports": [{"name": "reset_n"}],
        "test_ports": [{"name": "test"}],
        "clock_domains": domains,
        "initiators": initiators,
        "targets": [target],
        "connectivity": "all",
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }
    if spec["separate"]:
        cfg["read_write"] = "separate"
    if crossings:
        cfg["clock_crossings"] = crossings
        cfg["topology"] = {
            "request": {
                "nodes": [{"name": "req_sw", "clock_domain": "main"}],
                "links": [],
                "entries": [{"endpoint": f"s{s}", "node": "req_sw"} for s in range(num_sources(spec))],
                "exits": [{"endpoint": "t0", "node": "req_sw"}],
            },
            "response": {
                "nodes": [{"name": "rsp_sw", "clock_domain": "main"}],
                "links": [],
                "entries": [{"endpoint": "t0", "node": "rsp_sw"}],
                "exits": [{"endpoint": f"s{s}", "node": "rsp_sw"} for s in range(num_sources(spec))],
            },
        }
    return cfg


def build_transactions(spec):
    """Build deterministic write/read stimulus lists per initiator."""
    k = spec["k"]
    nsrc = num_sources(spec)
    src_bytes = spec["src_bits"] // 8
    full_size = src_bytes.bit_length() - 1
    mode = spec["mode"]
    # Each entry: (addr, id, len, size, burst, exp_resp)
    # Address bit 20 encodes target BRESP (1 -> SLVERR, 0 -> OKAY) for write-order checking.
    w_ops = {s: [] for s in range(nsrc)}
    r_ops = {s: [] for s in range(nsrc)}

    def make_addr(idx, slverr_bit=0):
        # Stride 256 bytes (bits 8..17); bit 20 is disjoint from all idx bits.
        base = ((idx & 0x3FF) << 8)
        if slverr_bit:
            base |= 0x100000
        return base

    w_seen = {}

    def next_slv(s, aid, seed=0):
        n = w_seen.get((s, aid), 0)
        w_seen[(s, aid)] = n + 1
        return (n ^ seed) & 1

    if mode == "split":
        r_cap, w_cap = spec["split"]
        # Phase 1: send w_cap + 4 writes while target holds B (proving write cap W holds).
        # Phase 2: send r_cap + 4 reads while writes stay held at W (proving read cap R is isolated).
        # On separate paths, dedicate half the sources to writes and half to reads so a stalled
        # write at one source's shared initiator pool does not lock out the independent read sources.
        w_srcs = list(range(nsrc // 2)) if spec["separate"] else list(range(nsrc))
        r_srcs = list(range(nsrc // 2, nsrc)) if spec["separate"] else list(range(nsrc))
        total_w = w_cap + 4
        for i in range(total_w):
            s = w_srcs[i % len(w_srcs)]
            aid = (i // len(w_srcs)) & 0xF
            slv = next_slv(s, aid, i & 1)
            w_ops[s].append((make_addr(i, slv), aid, 0, full_size, 1, 2 if slv else 0))
        for i in range(r_cap + 4):
            s = r_srcs[i % len(r_srcs)]
            aid = (i // len(r_srcs)) & 0xF
            r_ops[s].append((make_addr(256 + i, 0), aid, 1 if (i % 4 == 0) else 0, full_size, 1, 0))
    elif mode == "local_fairness":
        # Phase 0 (s0: 0): single probe read that stalls until timeout expires (failed = 1), so
        # all subsequent reads complete locally at t0 with no miss_gate serialization.
        # Phase 1 (s0: 1..24, s1: 0): fill slots 0..1 with 16-beat local reads from s0 (ids 0..1)
        # and slot 2 with a 16-beat local read from s1, then refill s0 continuously with cycling
        # IDs (2 in flight). Round-robin serves s1 at slot 2 after 2 reads instead of starving it.
        r_ops[0].append((0x0, 0, 0, full_size, 1, 2))
        for i in range(24):
            r_ops[0].append((0x1000 + (i & 7) * 64, i & 3, 15, full_size, 1, 2))
        r_ops[1].append((0x2000, 0, 15, full_size, 1, 2))
    elif mode == "boundary_standard":
        # Phase 0: fill all K=32 write slots with 32 unique (source, aid) keys + 4 overflow writes
        # to reallocate into isolated group-boundary slots (31, 7, 15, 23), drain to idle, then
        # stream 16 back-to-back same-ID writes on (s0, id 0) with alternating OKAY/SLVERR while
        # B returns on mixed even/odd cadence so push and same-ID release collide in the same cycle.
        for i in range(k + 4):
            s = i % nsrc
            aid = (i // nsrc) & 0xF
            seed = 1 if i == k - 1 else (0 if i == 15 else ((i >> 1) & 1))
            slv = next_slv(s, aid, seed)
            w_ops[s].append((make_addr(i, slv), aid, 0, full_size, 1, 2 if slv else 0))
        for i in range(16):
            slv = next_slv(0, 0)
            w_ops[0].append((make_addr(64 + i, slv), 0, 0, full_size, 1, 2 if slv else 0))
        # Phase 1: fill all K=32 read slots with 32 unique (source, aid) keys + 4 overflow reads
        # to reallocate into isolated group-boundary slots (31, 7, 15, 23).
        for i in range(k + 4):
            s = i % nsrc
            aid = (i // nsrc) & 0xF
            r_ops[s].append((make_addr(256 + i, 0), aid, 0, full_size, 1, 0))
        # Phase 2: mixed concurrent W/R traffic with multi-beat bursts and narrow WRAP reads.
        for i in range(16):
            s = i % nsrc
            aid = (i // nsrc) & 0x7
            slv = next_slv(s, aid)
            w_ops[s].append((make_addr(128 + i, slv), aid, 1 if (i % 4 == 0) else 0, full_size, 1, 2 if slv else 0))
        for i in range(16):
            s = i % nsrc
            aid = (i // nsrc) & 0x7
            if spec["protocol"] == "axi4" and i in (2, 3):
                addr = make_addr(512 + i, 0) + 8
                r_ops[s].append((addr, aid, 3, 3, 2, 0))
            else:
                r_ops[s].append((make_addr(512 + i, 0), aid, 1 if (i % 3 == 0) else 0, full_size, 1, 0))
    elif mode == "pooled":
        # 10 distinct keys on writes (s0 ids 0..4, s1 ids 0..4) + second burst on (s0, id 0),
        # plus 10 distinct keys on reads + second burst on (s0, id 0).
        s0_w_ids = [0, 1, 2, 3, 0, 4]
        s1_w_ids = [0, 1, 2, 3, 4]
        for idx, aid in enumerate(s0_w_ids):
            slv = 1 if (aid == 0 and idx == 4) else 0
            w_ops[0].append((make_addr(idx, slv), aid, 0, full_size, 1, 2 if slv else 0))
        for idx, aid in enumerate(s1_w_ids):
            w_ops[1].append((make_addr(32 + idx, 0), aid, 0, full_size, 1, 0))
        for idx, aid in enumerate(s0_w_ids):
            r_ops[0].append((make_addr(64 + idx, 0), aid, 1 if idx == 0 else 0, full_size, 1, 0))
        for idx, aid in enumerate(s1_w_ids):
            r_ops[1].append((make_addr(96 + idx, 0), aid, 0, full_size, 1, 0))
    elif mode == "timeout":
        # 20 reads + 12 writes = 32 live, all stall until timeout -> SLVERR, plus 4W + 4R post-expiry.
        for i in range(16):
            s = i % nsrc
            aid = (i // nsrc) & 0x3
            w_ops[s].append((make_addr(i, 0), aid, 0, full_size, 1, 2))
        for i in range(24):
            s = i % nsrc
            aid = (i // nsrc) & 0x3
            r_ops[s].append((make_addr(64 + i, 0), aid, 1 if (i % 3 == 0) else 0, full_size, 1, 2))
    elif mode == "separate_turn":
        # Shared K = 128 on separate paths: 78 writes + 78 reads across 3 sources (52 per source <= 64).
        # Target holds responses until 128 total bursts are live, exercising the last-entry turn rule.
        for i in range(78):
            s = i % nsrc
            aid = (i // nsrc) & 0xF
            slv = next_slv(s, aid)
            w_ops[s].append((make_addr(i, slv), aid, 0, full_size, 1, 2 if slv else 0))
        for i in range(78):
            s = i % nsrc
            aid = (i // nsrc) & 0xF
            r_ops[s].append((make_addr(256 + i, 0), aid, 1 if (i % 8 == 0) else 0, full_size, 1, 0))
    elif mode == "merge":
        # 256-bit sources -> 1024-bit target at K = 64: fill hold_total=48 with narrow/full INCRs
        # first (source packetizer splits >target-word WRAPs with kInFlight=4), then exercise all
        # WRAP shapes once responses are draining.
        for i in range(40):
            s = i % nsrc
            aid = (i // nsrc) & 0x7
            slv = next_slv(s, aid)
            if i >= 28 and i % 4 == 3:
                addr = make_addr(i, slv) + 32
                w_ops[s].append((addr, aid, 7, full_size, 2, 2 if slv else 0))
            else:
                sz = full_size if (i % 3 != 0) else (full_size - 1)
                ln = 3 if sz == full_size else 1
                w_ops[s].append((make_addr(i, slv), aid, ln, sz, 1, 2 if slv else 0))
        for i in range(40):
            s = i % nsrc
            aid = (i // nsrc) & 0x7
            if i >= 28 and i % 4 == 0:
                addr = make_addr(128 + i, 0) + 32
                r_ops[s].append((addr, aid, 3, full_size, 2, 0))
            elif i >= 28 and i % 4 == 1:
                addr = make_addr(128 + i, 0) + 32
                r_ops[s].append((addr, aid, 7, full_size, 2, 0))
            elif i >= 28 and i % 4 == 2:
                addr = make_addr(128 + i, 0) + 128
                r_ops[s].append((addr, aid, 7, full_size, 2, 0))
            else:
                r_ops[s].append((make_addr(128 + i, 0), aid, 3 if (i % 4 == 0) else 1, full_size, 1, 0))
    elif mode == "merge_unsplit":
        # 64-bit sources -> 256-bit target at K = 32 (source_wrap=64B > target_word=32B): WRAPs pass
        # unsplit to the fused outlet, exercising mode=0 passthrough, mode=1 single-word, mode=2
        # aligned WRAP reads, and shifted multi-word narrow WRAP writes at full pool K=32.
        for i in range(36):
            s = i % nsrc
            aid = (i // nsrc) & 0x7
            slv = next_slv(s, aid)
            if i % 4 == 1:
                # Shifted multi-word narrow WRAP write (8 x 8B = 64B = 2 target words, start +8).
                addr = make_addr(i, slv) + 8
                w_ops[s].append((addr, aid, 7, full_size, 2, 2 if slv else 0))
            elif i % 4 == 2:
                # Single-word narrow WRAP write (4 x 8B = 32B = 1 target word, start +8).
                addr = make_addr(i, slv) + 8
                w_ops[s].append((addr, aid, 3, full_size, 2, 2 if slv else 0))
            else:
                sz = full_size if (i % 3 != 0) else (full_size - 1)
                ln = 7 if sz == full_size else 3
                w_ops[s].append((make_addr(i, slv), aid, ln, sz, 1, 2 if slv else 0))
        for i in range(36):
            s = i % nsrc
            aid = (i // nsrc) & 0x7
            if i % 4 == 0:
                # Single-word narrow WRAP read (4 x 8B = 32B -> mode=1 INCR).
                addr = make_addr(128 + i, 0) + 8
                r_ops[s].append((addr, aid, 3, full_size, 2, 0))
            elif i % 4 == 1:
                # Unaligned multi-word narrow WRAP read (8 x 8B = 64B, start +8 -> mode=0 pass).
                addr = make_addr(128 + i, 0) + 8
                r_ops[s].append((addr, aid, 7, full_size, 2, 0))
            elif i % 4 == 2:
                # Aligned multi-word narrow WRAP read (8 x 8B = 64B, start +32 -> mode=2 WRAP).
                addr = make_addr(128 + i, 0) + 32
                r_ops[s].append((addr, aid, 7, full_size, 2, 0))
            else:
                r_ops[s].append((make_addr(128 + i, 0), aid, 7 if (i % 8 == 3) else 3, full_size, 1, 0))
    else:
        # Standard & folded: fill full pool K, then stream more with simultaneous alloc/release,
        # same-ID order with alternating OKAY/SLVERR, different-ID OOO, and narrow WRAP reads.
        w_total = k + 18
        r_total = k + 18
        for i in range(w_total):
            s = i % nsrc
            aid = ((i // nsrc) & 0x7) if i < k else ((i // nsrc) & 0xF)
            slv = next_slv(s, aid)
            w_ops[s].append((make_addr(i, slv), aid, 1 if (i % 8 == 0) else 0, full_size, 1, 2 if slv else 0))
        for i in range(8):
            slv = next_slv(0, 0)
            w_ops[0].append((make_addr(300 + i, slv), 0, 0, full_size, 1, 2 if slv else 0))
        for i in range(r_total):
            s = i % nsrc
            aid = ((i // nsrc) & 0x7) if i < k else ((i // nsrc) & 0xF)
            if mode == "standard" and spec["protocol"] == "axi4" and i in (k + 2, k + 3):
                addr = make_addr(512 + i, 0) + 8
                r_ops[s].append((addr, aid, 3, 3, 2, 0))
            else:
                r_ops[s].append((make_addr(512 + i, 0), aid, 1 if (i % 6 == 0) else 0, full_size, 1, 0))
    return w_ops, r_ops


def render_tb(mapping, spec):
    """Render a self-checking Verilog testbench for the generated network."""
    k = spec["k"]
    nsrc = num_sources(spec)
    src_bits = spec["src_bits"]
    src_bytes = src_bits // 8
    tgt_bits = spec["data_bits"]
    tgt_bytes = tgt_bits // 8
    t_id_w = next((p["width"] for p in mapping["ports"] if p["name"] == "nl_t_t0_awid"), 1)
    has_wid = any(p["name"] == "nl_t_t0_wid" for p in mapping["ports"])
    async_cdc = spec["async_cdc"]
    mode = spec["mode"]
    w_ops, r_ops = build_transactions(spec)

    # Port declarations & DUT hookup
    decls = []
    conns = []
    for p in mapping["ports"]:
        pname, w = p["name"], p["width"]
        kind = "reg" if p["direction"] == "input" else "wire"
        init = " = 0" if kind == "reg" else ""
        span = f"[{w - 1}:0] " if w > 1 else ""
        decls.append(f"  {kind} {span}{pname}{init};")
        conns.append(f".{pname}({pname})")

    max_w = max([len(w_ops[s]) for s in range(nsrc)] + [1])
    max_r = max([len(r_ops[s]) for s in range(nsrc)] + [1])
    qdepth = max(k + 32, 64)
    if mode == "split":
        r_cap, w_cap = spec["split"]
        hold_total = k
        hold_w_cap = w_cap
        hold_r_cap = r_cap
    elif mode == "pooled":
        hold_total = 9
        hold_w_cap = k
        hold_r_cap = k
    elif mode == "timeout":
        hold_total = 9999
        hold_w_cap = k
        hold_r_cap = k
    elif mode == "merge":
        hold_total = min(k, 48)
        hold_w_cap = k
        hold_r_cap = k
    else:
        hold_total = k
        hold_w_cap = k
        hold_r_cap = k

    def rom_init(prefix, ops_dict):
        lines = []
        for s in range(nsrc):
            for idx, (addr, aid, ln, sz, brst, resp) in enumerate(ops_dict[s]):
                lines.append(
                    f"    {prefix}_addr[{s}][{idx}] = 32'h{addr:08x}; "
                    f"{prefix}_id[{s}][{idx}] = 4'd{aid}; "
                    f"{prefix}_len[{s}][{idx}] = 8'd{ln}; "
                    f"{prefix}_size[{s}][{idx}] = 3'd{sz}; "
                    f"{prefix}_burst[{s}][{idx}] = 2'd{brst}; "
                    f"{prefix}_resp[{s}][{idx}] = 2'd{resp};"
                )
        return "\n".join(lines)

    clk_gen = (
        "  always #5 clk_main = ~clk_main;\n"
        "  always #7 clk_mem = ~clk_mem;\n"
        if async_cdc else
        "  always #5 clk_main = ~clk_main;\n"
    )
    t_clk = "clk_mem" if async_cdc else "clk_main"
    src_clk = "clk_main"

    seeds = [0xACE1, 0xBEEF, 0xCAFE, 0xD00D]

    def src_block(s):
        p = f"nl_i_s{s}_"
        nw = len(w_ops[s])
        nr = len(r_ops[s])
        return f"""
  // -------- Initiator s{s} --------
  integer s{s}_aw_idx, s{s}_w_idx, s{s}_w_beat;
  reg [1:0]  s{s}_bexp [0:15][0:{qdepth - 1}];
  integer    s{s}_bhead [0:15], s{s}_btail [0:15];
  reg [31:0] s{s}_raddr [0:15][0:{qdepth - 1}];
  reg [7:0]  s{s}_rlen  [0:15][0:{qdepth - 1}];
  reg [2:0]  s{s}_rsize [0:15][0:{qdepth - 1}];
  reg [1:0]  s{s}_rbrst [0:15][0:{qdepth - 1}];
  reg [1:0]  s{s}_rresp [0:15][0:{qdepth - 1}];
  integer    s{s}_rhead [0:15], s{s}_rtail [0:15], s{s}_rbeat [0:15];
  reg [15:0] s{s}_lfsr;
  reg [31:0] s{s}_cur_waddr, s{s}_cur_raddr;
  integer    s{s}_r_lane, s{s}_r_id, s{s}_b_id;
  integer    s{s}_r_bytes, s{s}_r_off, s{s}_w_bytes, s{s}_w_off;
  reg [7:0]  s{s}_got_byte, s{s}_exp_byte;
  reg [31:0] s{s}_r_container, s{s}_r_base;

  always @(posedge {src_clk}) begin
    if (!reset_n) begin
      s{s}_aw_idx <= 0; s{s}_w_idx <= 0; s{s}_w_beat <= 0; s{s}_b_done <= 0;
      s{s}_ar_idx <= 0; s{s}_r_done <= 0;
      s{s}_lfsr <= 16'h{seeds[s]:04x};
      {p}awvalid <= 0; {p}awid <= 0; {p}awaddr <= 0; {p}awlen <= 0;
      {p}awsize <= 0; {p}awburst <= 1; {p}awcache <= 4'b0011; {p}awprot <= 0;
      {p}wvalid <= 0; {p}wdata <= 0; {p}wstrb <= 0; {p}wlast <= 0;
      {p}arvalid <= 0; {p}arid <= 0; {p}araddr <= 0; {p}arlen <= 0;
      {p}arsize <= 0; {p}arburst <= 1; {p}arcache <= 4'b0011; {p}arprot <= 0;
      {p}bready <= 1; {p}rready <= 1;
      for (s{s}_b_id = 0; s{s}_b_id < 16; s{s}_b_id = s{s}_b_id + 1) begin
        s{s}_bhead[s{s}_b_id] <= 0; s{s}_btail[s{s}_b_id] <= 0;
        s{s}_rhead[s{s}_b_id] <= 0; s{s}_rtail[s{s}_b_id] <= 0;
        s{s}_rbeat[s{s}_b_id] <= 0;
      end
    end else begin
      s{s}_lfsr <= {{s{s}_lfsr[14:0], s{s}_lfsr[15] ^ s{s}_lfsr[13] ^ s{s}_lfsr[12] ^ s{s}_lfsr[10]}};
      if (lf_hold_rready) begin
        {p}bready <= 1'b1;
        {p}rready <= 1'b0;
      end else if (bp_enable) begin
        {p}bready <= (s{s}_lfsr[1:0] != 2'b00);
        {p}rready <= (s{s}_lfsr[3:2] != 2'b00);
      end else begin
        {p}bready <= 1'b1;
        {p}rready <= 1'b1;
      end

      // AW channel
      if ({p}awvalid && {p}awready) begin
        s{s}_bexp[{p}awid][s{s}_btail[{p}awid] % {qdepth}] <= w_resp[{s}][s{s}_aw_idx];
        s{s}_btail[{p}awid] <= s{s}_btail[{p}awid] + 1;
        s{s}_aw_idx <= s{s}_aw_idx + 1;
        {p}awvalid <= 1'b0;
      end else if (!{p}awvalid && s{s}_aw_idx < {nw} && allow_w_issue(s{s}_aw_idx, {s})) begin
        {p}awvalid <= 1'b1;
        {p}awid    <= w_id[{s}][s{s}_aw_idx];
        {p}awaddr  <= w_addr[{s}][s{s}_aw_idx];
        {p}awlen   <= w_len[{s}][s{s}_aw_idx];
        {p}awsize  <= w_size[{s}][s{s}_aw_idx];
        {p}awburst <= w_burst[{s}][s{s}_aw_idx];
      end

      // W channel
      if ({p}wvalid && {p}wready) begin
        if ({p}wlast) begin
          s{s}_w_idx <= s{s}_w_idx + 1;
          s{s}_w_beat <= 0;
        end else begin
          s{s}_w_beat <= s{s}_w_beat + 1;
        end
        {p}wvalid <= 1'b0;
      end else if (!{p}wvalid && s{s}_w_idx < {nw} && (s{s}_w_idx < s{s}_aw_idx || ({p}awvalid && s{s}_w_idx == s{s}_aw_idx))) begin
        s{s}_w_bytes = (1 << w_size[{s}][s{s}_w_idx]);
        if (w_burst[{s}][s{s}_w_idx] == 2'd2) begin
          s{s}_r_container = (w_len[{s}][s{s}_w_idx] + 1) * s{s}_w_bytes;
          s{s}_r_base = w_addr[{s}][s{s}_w_idx] & ~(s{s}_r_container - 1);
          s{s}_cur_waddr = s{s}_r_base | ((w_addr[{s}][s{s}_w_idx] + s{s}_w_beat * s{s}_w_bytes) & (s{s}_r_container - 1));
        end else begin
          s{s}_cur_waddr = w_addr[{s}][s{s}_w_idx] + s{s}_w_beat * s{s}_w_bytes;
        end
        s{s}_w_off = s{s}_cur_waddr & ({src_bytes} - 1);
        {p}wvalid <= 1'b1;
        {p}wlast  <= (s{s}_w_beat == w_len[{s}][s{s}_w_idx]);
        {p}wdata  <= fill_word_src(s{s}_cur_waddr & ~32'd{src_bytes - 1});
        {p}wstrb  <= make_strb_src(s{s}_w_off, s{s}_w_bytes);
      end

      // AR channel
      if ({p}arvalid && {p}arready) begin
        s{s}_raddr[{p}arid][s{s}_rtail[{p}arid] % {qdepth}] <= r_addr[{s}][s{s}_ar_idx];
        s{s}_rlen[{p}arid][s{s}_rtail[{p}arid] % {qdepth}]  <= r_len[{s}][s{s}_ar_idx];
        s{s}_rsize[{p}arid][s{s}_rtail[{p}arid] % {qdepth}] <= r_size[{s}][s{s}_ar_idx];
        s{s}_rbrst[{p}arid][s{s}_rtail[{p}arid] % {qdepth}] <= r_burst[{s}][s{s}_ar_idx];
        s{s}_rresp[{p}arid][s{s}_rtail[{p}arid] % {qdepth}] <= r_resp[{s}][s{s}_ar_idx];
        s{s}_rtail[{p}arid] <= s{s}_rtail[{p}arid] + 1;
        s{s}_ar_idx <= s{s}_ar_idx + 1;
        {p}arvalid <= 1'b0;
      end else if (!{p}arvalid && s{s}_ar_idx < {nr} && allow_r_issue(s{s}_ar_idx, {s})) begin
        {p}arvalid <= 1'b1;
        {p}arid    <= r_id[{s}][s{s}_ar_idx];
        {p}araddr  <= r_addr[{s}][s{s}_ar_idx];
        {p}arlen   <= r_len[{s}][s{s}_ar_idx];
        {p}arsize  <= r_size[{s}][s{s}_ar_idx];
        {p}arburst <= r_burst[{s}][s{s}_ar_idx];
      end

      // B scoreboard
      if ({p}bvalid && {p}bready) begin
        s{s}_b_id = {p}bid;
        if (s{s}_bhead[s{s}_b_id] >= s{s}_btail[s{s}_b_id]) begin
          $display("ASSERT_FAIL: s{s} unexpected B bid=%0d", s{s}_b_id);
          $finish(1);
        end
        if ({p}bresp !== s{s}_bexp[s{s}_b_id][s{s}_bhead[s{s}_b_id] % {qdepth}]) begin
          $display("ASSERT_FAIL: s{s} B order/resp mismatch bid=%0d got=%0d exp=%0d idx=%0d",
                   s{s}_b_id, {p}bresp, s{s}_bexp[s{s}_b_id][s{s}_bhead[s{s}_b_id] % {qdepth}],
                   s{s}_bhead[s{s}_b_id]);
          $finish(1);
        end
        s{s}_bhead[s{s}_b_id] <= s{s}_bhead[s{s}_b_id] + 1;
        s{s}_b_done <= s{s}_b_done + 1;
      end

      // R scoreboard
      if ({p}rvalid && {p}rready) begin
        s{s}_r_id = {p}rid;
        if (s{s}_rhead[s{s}_r_id] >= s{s}_rtail[s{s}_r_id]) begin
          $display("ASSERT_FAIL: s{s} unexpected R rid=%0d", s{s}_r_id);
          $finish(1);
        end
        s{s}_r_bytes = (1 << s{s}_rsize[s{s}_r_id][s{s}_rhead[s{s}_r_id] % {qdepth}]);
        s{s}_cur_raddr = s{s}_raddr[s{s}_r_id][s{s}_rhead[s{s}_r_id] % {qdepth}];
        if (s{s}_rbrst[s{s}_r_id][s{s}_rhead[s{s}_r_id] % {qdepth}] == 2'd2) begin
          s{s}_r_container = (s{s}_rlen[s{s}_r_id][s{s}_rhead[s{s}_r_id] % {qdepth}] + 1) * s{s}_r_bytes;
          s{s}_r_base = s{s}_cur_raddr & ~(s{s}_r_container - 1);
          s{s}_cur_raddr = s{s}_r_base | ((s{s}_cur_raddr + s{s}_rbeat[s{s}_r_id] * s{s}_r_bytes) & (s{s}_r_container - 1));
        end else begin
          s{s}_cur_raddr = s{s}_cur_raddr + s{s}_rbeat[s{s}_r_id] * s{s}_r_bytes;
        end
        if ({p}rresp !== s{s}_rresp[s{s}_r_id][s{s}_rhead[s{s}_r_id] % {qdepth}]) begin
          $display("ASSERT_FAIL: s{s} R resp mismatch rid=%0d got=%0d exp=%0d",
                   s{s}_r_id, {p}rresp, s{s}_rresp[s{s}_r_id][s{s}_rhead[s{s}_r_id] % {qdepth}]);
          $finish(1);
        end
        if (s{s}_rresp[s{s}_r_id][s{s}_rhead[s{s}_r_id] % {qdepth}] == 2'd0) begin
          s{s}_r_off = s{s}_cur_raddr & ({src_bytes} - 1);
          for (s{s}_r_lane = 0; s{s}_r_lane < {src_bytes}; s{s}_r_lane = s{s}_r_lane + 1) begin
            if (s{s}_r_lane >= s{s}_r_off && s{s}_r_lane < s{s}_r_off + s{s}_r_bytes) begin
              s{s}_got_byte = ({p}rdata >> (s{s}_r_lane * 8)) & 8'hFF;
              s{s}_exp_byte = byte_of((s{s}_cur_raddr & ~32'd{src_bytes - 1}) + s{s}_r_lane);
              if (s{s}_got_byte !== s{s}_exp_byte) begin
                $display("ASSERT_FAIL: s{s} R data mismatch rid=%0d addr=%08x lane=%0d got=%02x exp=%02x beat=%0d",
                         s{s}_r_id, s{s}_cur_raddr, s{s}_r_lane, s{s}_got_byte, s{s}_exp_byte, s{s}_rbeat[s{s}_r_id]);
                $finish(1);
              end
            end
          end
        end else if (s{s}_rresp[s{s}_r_id][s{s}_rhead[s{s}_r_id] % {qdepth}] == 2'd3) begin
          if ({p}rdata !== {src_bits}'d0) begin
            $display("ASSERT_FAIL: s{s} DECERR read returned nonzero data rid=%0d data=%0x",
                     s{s}_r_id, {p}rdata);
            $finish(1);
          end
        end
        if ({p}rlast !== (s{s}_rbeat[s{s}_r_id] == s{s}_rlen[s{s}_r_id][s{s}_rhead[s{s}_r_id] % {qdepth}])) begin
          $display("ASSERT_FAIL: s{s} R last mismatch rid=%0d beat=%0d len=%0d rlast=%0d",
                   s{s}_r_id, s{s}_rbeat[s{s}_r_id],
                   s{s}_rlen[s{s}_r_id][s{s}_rhead[s{s}_r_id] % {qdepth}], {p}rlast);
          $finish(1);
        end
        if ({p}rlast) begin
          s{s}_rhead[s{s}_r_id] <= s{s}_rhead[s{s}_r_id] + 1;
          s{s}_rbeat[s{s}_r_id] <= 0;
          s{s}_r_done <= s{s}_r_done + 1;
        end else begin
          s{s}_rbeat[s{s}_r_id] <= s{s}_rbeat[s{s}_r_id] + 1;
        end
      end
    end
  end
"""

    b_done_sum = " + ".join(f"s{s}_b_done" for s in range(nsrc))
    r_done_sum = " + ".join(f"s{s}_r_done" for s in range(nsrc))
    all_src_blocks = "".join(src_block(s) for s in range(nsrc))

    if mode == "split":
        r_cap, w_cap = spec["split"]
        if spec["separate"]:
            issue_helpers = """
  function allow_w_issue;
    input integer idx;
    input integer src;
    begin
      allow_w_issue = 1'b1;
    end
  endfunction
  function allow_r_issue;
    input integer idx;
    input integer src;
    begin
      // Separate paths: hold reads until W writes + 4 blocked writes sit at target, proving zero starvation.
      allow_r_issue = (split_phase >= 1);
    end
  endfunction
"""
        else:
            # Shared request channel: issue w_cap writes and r_cap reads in phase 0, then hold B/R
            # while issuing ONLY the 4 extra writes in phase 1 (so a stalled read cannot hide an
            # off-by-one write cap on the shared request wire), then also enable the 4 extra reads
            # in phase 2 before releasing B and R in phase 3.
            w_p0 = [sum(1 for i in range(w_cap) if i % nsrc == s) for s in range(nsrc)]
            r_p0 = [sum(1 for i in range(r_cap) if i % nsrc == s) for s in range(nsrc)]
            w_cases = " else ".join(f"if (src == {s}) allow_w_issue = (idx < {w_p0[s]}) || (split_phase >= 1);" for s in range(nsrc))
            r_cases = " else ".join(f"if (src == {s}) allow_r_issue = (idx < {r_p0[s]}) || (split_phase >= 2);" for s in range(nsrc))
            issue_helpers = f"""
  function allow_w_issue;
    input integer idx;
    input integer src;
    begin
      {w_cases}
      else allow_w_issue = 1'b0;
    end
  endfunction
  function allow_r_issue;
    input integer idx;
    input integer src;
    begin
      {r_cases}
      else allow_r_issue = 1'b0;
    end
  endfunction
"""
    elif mode == "boundary_standard":
        issue_helpers = """
  function allow_w_issue;
    input integer idx;
    input integer src;
    begin
      if (bs_phase < 6) allow_w_issue = (idx < 18);
      else if (bs_phase == 6) allow_w_issue = (src == 0) ? (idx < 34) : (idx < 18);
      else if (bs_phase >= 12) allow_w_issue = 1'b1;
      else allow_w_issue = 1'b0;
    end
  endfunction
  function allow_r_issue;
    input integer idx;
    input integer src;
    begin
      if (bs_phase >= 7 && bs_phase < 12) allow_r_issue = (idx < 18);
      else if (bs_phase >= 12) allow_r_issue = 1'b1;
      else allow_r_issue = 1'b0;
    end
  endfunction
"""
    elif mode == "local_fairness":
        issue_helpers = """
  function allow_w_issue;
    input integer idx;
    input integer src;
    begin
      allow_w_issue = 1'b0;
    end
  endfunction
  function allow_r_issue;
    input integer idx;
    input integer src;
    begin
      if (src == 0) begin
        if (lf_phase == 0) allow_r_issue = (idx < 1);
        else if (lf_phase == 1) allow_r_issue = (idx < 2);
        else if (lf_phase == 2) allow_r_issue = (idx < 3);
        else if (lf_phase == 3) allow_r_issue = 1'b0;
        else allow_r_issue = (idx < 25) && ((s0_ar_idx - s0_r_done) < 2);
      end else begin
        if (lf_phase == 3) allow_r_issue = (idx < 1);
        else allow_r_issue = 1'b0;
      end
    end
  endfunction
"""
    elif mode == "pooled":
        issue_helpers = """
  function allow_w_issue;
    input integer idx;
    input integer src;
    begin
      if (idx < 4) allow_w_issue = 1'b1;
      else if (src == 0 && idx == 4) allow_w_issue = (pool_stage >= 1);
      else allow_w_issue = (pool_stage >= 2);
    end
  endfunction
  function allow_r_issue;
    input integer idx;
    input integer src;
    begin
      allow_r_issue = (pool_stage >= 4);
    end
  endfunction
"""
    elif mode == "timeout":
        issue_helpers = """
  function allow_w_issue;
    input integer idx;
    input integer src;
    begin
      allow_w_issue = (idx < 6) || (post_timeout_ok);
    end
  endfunction
  function allow_r_issue;
    input integer idx;
    input integer src;
    begin
      allow_r_issue = (idx < 10) || (post_timeout_ok);
    end
  endfunction
"""
    else:
        issue_helpers = """
  function allow_w_issue;
    input integer idx;
    input integer src;
    begin
      allow_w_issue = 1'b1;
    end
  endfunction
  function allow_r_issue;
    input integer idx;
    input integer src;
    begin
      allow_r_issue = 1'b1;
    end
  endfunction
"""

    wid_check = ""
    if has_wid:
        wid_check = """
        if (wbuf_id[wbuf_head] !== tw_id[tw_wptr]) begin
          $display("ASSERT_FAIL: AXI3 WID mismatch got=%0d exp=%0d",
                   wbuf_id[wbuf_head], tw_id[tw_wptr]);
          $finish(1);
        end
"""

    total_w_expected = sum(len(w_ops[s]) for s in range(nsrc))
    total_r_expected = sum(len(r_ops[s]) for s in range(nsrc))
    # Never wrap target history ring so newest-first OOO B/R scan cannot overwrite an older live slot.
    t_cap_slots = max(total_w_expected + 4, total_r_expected + 4, k + 8, 136)
    wbuf_slots = max(k * 4 + 32, 256)
    if mode == "timeout":
        timeout_ctrl = f"""
  reg post_timeout_ok;
  always @(posedge {t_clk}) begin
    if (!reset_n) begin
      post_timeout_ok <= 1'b0;
    end else begin
      if (nl_t_t0_timed_out) post_timeout_ok <= 1'b1;
    end
  end
"""
    else:
        timeout_ctrl = "  wire post_timeout_ok = 1'b0;\n"

    if mode == "split":
        r_cap, w_cap = spec["split"]
        if spec["separate"]:
            split_ctrl = f"""
  integer split_phase, split_dwell;
  always @(posedge {t_clk}) begin
    if (!reset_n) begin
      split_phase <= 0; split_dwell <= 0;
    end else if (split_phase == 0 && t_live_w == {w_cap}) begin
      if (split_dwell < 60) split_dwell <= split_dwell + 1;
      else begin
        split_phase <= 1;
        split_dwell <= 0;
      end
    end else if (split_phase == 1 && t_live_w == {w_cap} && t_live_r == {r_cap}) begin
      if (split_dwell < 60) split_dwell <= split_dwell + 1;
      else begin
        split_phase <= 2;
        split_dwell <= 0;
      end
    end
  end
"""
        else:
            split_ctrl = f"""
  integer split_phase, split_dwell;
  always @(posedge {t_clk}) begin
    if (!reset_n) begin
      split_phase <= 0; split_dwell <= 0;
    end else if (split_phase == 0 && t_live_w == {w_cap} && t_live_r == {r_cap}) begin
      split_phase <= 1;
      split_dwell <= 0;
    end else if (split_phase == 1) begin
      if (split_dwell < 40) split_dwell <= split_dwell + 1;
      else begin
        split_phase <= 2;
        split_dwell <= 0;
      end
    end else if (split_phase == 2) begin
      if (split_dwell < 40) split_dwell <= split_dwell + 1;
      else begin
        split_phase <= 3;
        split_dwell <= 0;
      end
    end
  end
"""
    else:
        split_ctrl = "  wire [1:0] split_phase = 0;\n"

    if mode == "boundary_standard":
        boundary_ctrl = f"""
  integer bs_phase, bs_dwell, bs_b_tick;
  reg bs_stream_open;
  wire [5:0] bs_pick_w = (bs_phase == 1) ? 6'd31 :
                         (bs_phase == 2) ? 6'd7  :
                         (bs_phase == 3) ? 6'd15 : 6'd23;
  wire [5:0] bs_pick_r = (bs_phase == 8) ? 6'd31 :
                         (bs_phase == 9) ? 6'd7  :
                         (bs_phase == 10) ? 6'd15 : 6'd23;
  always @(posedge {t_clk}) begin
    if (!reset_n) begin
      bs_phase <= 0; bs_dwell <= 0; bs_b_tick <= 0; bs_stream_open <= 1'b0;
    end else begin
      if (bs_phase == 0 && tw_tail == 32 && tw_wptr == 32 && t_live_w == 32) begin
        if (bs_dwell < 10) bs_dwell <= bs_dwell + 1;
        else begin bs_phase <= 1; bs_dwell <= 0; end
      end else if (bs_phase == 1 && tw_tail == 33 && tw_wptr == 33 && t_live_w == 32) begin
        bs_phase <= 2;
      end else if (bs_phase == 2 && tw_tail == 34 && tw_wptr == 34 && t_live_w == 32) begin
        bs_phase <= 3;
      end else if (bs_phase == 3 && tw_tail == 35 && tw_wptr == 35 && t_live_w == 32) begin
        bs_phase <= 4;
      end else if (bs_phase == 4 && tw_tail == 36 && tw_wptr == 36 && t_live_w == 32) begin
        bs_phase <= 5; bs_dwell <= 0;
      end else if (bs_phase == 5 && ({b_done_sum} == 36) && t_live_w == 0) begin
        if (bs_dwell < 4) bs_dwell <= bs_dwell + 1;
        else begin bs_phase <= 6; bs_dwell <= 0; bs_b_tick <= 0; bs_stream_open <= 1'b0; end
      end else if (bs_phase == 6) begin
        bs_b_tick <= bs_b_tick + 1;
        if (t_live_w >= 4) bs_stream_open <= 1'b1;
        if ({b_done_sum} == 52) begin
          if (bs_dwell < 4) bs_dwell <= bs_dwell + 1;
          else begin bs_phase <= 7; bs_dwell <= 0; end
        end
      end else if (bs_phase == 7 && tr_tail == 32 && t_live_r == 32) begin
        if (bs_dwell < 10) bs_dwell <= bs_dwell + 1;
        else begin bs_phase <= 8; bs_dwell <= 0; end
      end else if (bs_phase == 8 && tr_tail == 33 && t_live_r == 32) begin
        bs_phase <= 9;
      end else if (bs_phase == 9 && tr_tail == 34 && t_live_r == 32) begin
        bs_phase <= 10;
      end else if (bs_phase == 10 && tr_tail == 35 && t_live_r == 32) begin
        bs_phase <= 11;
      end else if (bs_phase == 11 && tr_tail == 36 && t_live_r == 32) begin
        bs_phase <= 12;
      end
    end
  end
"""
    else:
        boundary_ctrl = (
            "  wire [3:0] bs_phase = 0; wire [5:0] bs_pick_w = 0; wire [5:0] bs_pick_r = 0;\n"
            "  wire [1:0] bs_b_tick = 0; wire bs_stream_open = 1'b0;\n"
        )

    if mode == "local_fairness":
        lf_ctrl = f"""
  integer lf_phase, lf_dwell;
  integer lf_p1_s0_at_s1;
  reg lf_hold_rready, lf_p1_seen;
  always @(posedge {src_clk}) begin
    if (!reset_n) begin
      lf_phase <= 0; lf_dwell <= 0;
      lf_hold_rready <= 1'b0;
      lf_p1_seen <= 1'b0;
      lf_p1_s0_at_s1 <= 999;
    end else begin
      if (lf_phase == 0 && nl_t_t0_timed_out && s0_r_done == 1) begin
        if (lf_dwell < 4) lf_dwell <= lf_dwell + 1;
        else begin lf_phase <= 1; lf_dwell <= 0; lf_hold_rready <= 1'b1; end
      end else if (lf_phase == 1 && s0_ar_idx >= 2) begin
        if (lf_dwell < 10) lf_dwell <= lf_dwell + 1;
        else begin lf_phase <= 2; lf_dwell <= 0; end
      end else if (lf_phase == 2 && s0_ar_idx >= 3) begin
        if (lf_dwell < 10) lf_dwell <= lf_dwell + 1;
        else begin lf_phase <= 3; lf_dwell <= 0; end
      end else if (lf_phase == 3 && s1_ar_idx >= 1) begin
        if (lf_dwell < 10) lf_dwell <= lf_dwell + 1;
        else begin lf_phase <= 4; lf_dwell <= 0; lf_hold_rready <= 1'b0; end
      end else if (lf_phase == 4) begin
        if (!lf_p1_seen && s1_r_done >= 1) begin
          lf_p1_seen <= 1'b1;
          lf_p1_s0_at_s1 <= s0_r_done - 1;
        end
      end
    end
  end
"""
    else:
        lf_ctrl = "  wire [2:0] lf_phase = 0; wire lf_hold_rready = 1'b0;\n"

    if mode == "pooled":
        pool_ctrl = f"""
  integer pool_stage, pool_dwell, pool_rel_one;
  always @(posedge {t_clk}) begin
    if (!reset_n) begin
      pool_stage <= 0; pool_dwell <= 0; pool_rel_one <= 0;
    end else begin
      if (pool_stage == 0 && t_live_w == 8) begin
        if (pool_dwell < 20) pool_dwell <= pool_dwell + 1;
        else begin
          pool_stage <= 1;
          pool_dwell <= 0;
        end
      end else if (pool_stage == 1 && t_live_w == 9) begin
        pool_stage <= 2;
        pool_dwell <= 0;
      end else if (pool_stage == 2) begin
        if (pool_dwell < 30) begin
          pool_dwell <= pool_dwell + 1;
          if (t_live_w > 9) begin
            $display("ASSERT_FAIL: pooled ID exhaustion broken, t_live_w=%0d > 9", t_live_w);
            $finish(1);
          end
        end else if (!pool_rel_one) begin
          pool_rel_one <= 1;
          pool_dwell <= 31;
        end else if (pool_dwell < 70) begin
          pool_dwell <= pool_dwell + 1;
          if (b_released_one && pool_dwell >= 38 && t_live_w > 8) begin
            $display("ASSERT_FAIL: pooled ID reused before last burst completed, t_live_w=%0d", t_live_w);
            $finish(1);
          end
        end else begin
          pool_stage <= 3;
          pool_dwell <= 0;
        end
      end else if (pool_stage == 3 && {b_done_sum} == {total_w_expected}) begin
        pool_stage <= 4;
        pool_dwell <= 0;
      end
    end
  end
"""
    else:
        pool_ctrl = "  wire [3:0] pool_stage = 0; wire pool_rel_one = 0;\n"

    if mode == "timeout":
        can_send_b_expr = "1'b0"
        can_send_r_expr = "1'b0"
    elif mode == "split":
        split_open_phase = 2 if spec["separate"] else 3
        can_send_b_expr = f"(split_phase >= {split_open_phase})"
        can_send_r_expr = f"(split_phase >= {split_open_phase})"
    elif mode == "boundary_standard":
        can_send_b_expr = (
            "(bs_phase == 5) || (bs_phase == 6 && bs_stream_open && (bs_b_tick[1:0] != 2'b10)) || "
            "(bs_phase >= 12) || ((bs_phase >= 1 && bs_phase <= 4) && (bs_rel_phase != bs_phase))"
        )
        can_send_r_expr = "(bs_phase >= 12) || ((bs_phase >= 8 && bs_phase <= 11) && (bs_rel_phase != bs_phase))"
    elif mode == "local_fairness":
        can_send_b_expr = "1'b0"
        can_send_r_expr = "1'b0"
    elif mode == "pooled":
        can_send_b_expr = "(pool_stage >= 3) || (pool_rel_one && !b_released_one)"
        can_send_r_expr = "(pool_stage >= 4) && (t_live_r >= 8 || r_release_open)"
    else:
        can_send_b_expr = "release_open"
        can_send_r_expr = "release_open"

    extra_checks = ""
    if mode == "split":
        r_cap, w_cap = spec["split"]
        extra_checks = f"""
      if (peak_live_w != {w_cap}) begin
        $display("ASSERT_FAIL: split peak writes got=%0d exp=%0d", peak_live_w, {w_cap});
        $finish(1);
      end
      if (peak_live_r != {r_cap}) begin
        $display("ASSERT_FAIL: split peak reads got=%0d exp=%0d", peak_live_r, {r_cap});
        $finish(1);
      end
      if (peak_live_total != {k}) begin
        $display("ASSERT_FAIL: split peak total got=%0d exp=%0d", peak_live_total, {k});
        $finish(1);
      end
"""
    elif mode == "local_fairness":
        extra_checks = """
      if (!nl_t_t0_timed_out) begin
        $display("ASSERT_FAIL: expected nl_t_t0_timed_out high for local_fairness");
        $finish(1);
      end
      if (!lf_p1_seen || lf_p1_s0_at_s1 > 6) begin
        $display("ASSERT_FAIL: round-robin local read starvation seen=%0d s0_at_s1=%0d",
                 lf_p1_seen, lf_p1_s0_at_s1);
        $finish(1);
      end
"""
    elif mode == "boundary_standard":
        extra_checks = f"""
      if (peak_live_w != {k}) begin
        $display("ASSERT_FAIL: boundary peak writes got=%0d exp=%0d", peak_live_w, {k});
        $finish(1);
      end
      if (peak_live_r != {k}) begin
        $display("ASSERT_FAIL: boundary peak reads got=%0d exp=%0d", peak_live_r, {k});
        $finish(1);
      end
      if (peak_live_total != {k}) begin
        $display("ASSERT_FAIL: boundary peak total got=%0d exp=%0d", peak_live_total, {k});
        $finish(1);
      end
      if (simul_alloc_rel == 0) begin
        $display("ASSERT_FAIL: never observed simultaneous allocation and release");
        $finish(1);
      end
"""
    elif mode == "timeout":
        extra_checks = f"""
      if (!nl_t_t0_timed_out) begin
        $display("ASSERT_FAIL: expected nl_t_t0_timed_out high");
        $finish(1);
      end
      if (peak_live_total < {k}) begin
        $display("ASSERT_FAIL: timeout pool never filled to %0d (peak=%0d)", {k}, peak_live_total);
        $finish(1);
      end
"""
    elif mode == "pooled":
        extra_checks = """
      if (peak_live_w < 9) begin
        $display("ASSERT_FAIL: expected pooled writes to reach 9 live (8 keys + 1 shared), got %0d", peak_live_w);
        $finish(1);
      end
"""
    elif mode == "merge":
        extra_checks = f"""
      if (peak_live_total < {hold_total}) begin
        $display("ASSERT_FAIL: merge target pool never filled to %0d (peak=%0d)", {hold_total}, peak_live_total);
        $finish(1);
      end
      if (merge_small_wrap_incr < 12) begin
        $display("ASSERT_FAIL: expected >=12 wide merged target ARs, got %0d", merge_small_wrap_incr);
        $finish(1);
      end
"""
    elif mode == "merge_unsplit":
        extra_checks = f"""
      if (peak_live_total < {hold_total}) begin
        $display("ASSERT_FAIL: merge_unsplit target pool never filled to %0d (peak=%0d)", {hold_total}, peak_live_total);
        $finish(1);
      end
      if (merge_unalign_wrap_pass != 9) begin
        $display("ASSERT_FAIL: expected 9 unaligned multi-word narrow WRAP passthrough ARs, got %0d", merge_unalign_wrap_pass);
        $finish(1);
      end
      if (merge_align_wrap_wide != 9) begin
        $display("ASSERT_FAIL: expected 9 aligned multi-word narrow WRAP merged ARs, got %0d", merge_align_wrap_wide);
        $finish(1);
      end
      if (merge_small_wrap_incr < 9) begin
        $display("ASSERT_FAIL: expected >=9 single-word narrow WRAP merged INCR ARs, got %0d", merge_small_wrap_incr);
        $finish(1);
      end
"""
    else:
        extra_checks = f"""
      if (peak_live_total < {hold_total}) begin
        $display("ASSERT_FAIL: target pool never filled to %0d (peak=%0d)", {hold_total}, peak_live_total);
        $finish(1);
      end
      if (peak_live_total > {k}) begin
        $display("ASSERT_FAIL: target pool exceeded K=%0d (peak=%0d)", {k}, peak_live_total);
        $finish(1);
      end
      if (simul_alloc_rel == 0 && {1 if mode == 'standard' else 0}) begin
        $display("ASSERT_FAIL: never observed simultaneous allocation and release");
        $finish(1);
      end
"""

    return f"""`timescale 1ns/1ps
module tb;
{chr(10).join(decls)}

  {mapping['module']} dut({", ".join(conns)});

  reg [31:0] w_addr [0:{nsrc - 1}][0:{max_w - 1}];
  reg [3:0]  w_id   [0:{nsrc - 1}][0:{max_w - 1}];
  reg [7:0]  w_len  [0:{nsrc - 1}][0:{max_w - 1}];
  reg [2:0]  w_size [0:{nsrc - 1}][0:{max_w - 1}];
  reg [1:0]  w_burst[0:{nsrc - 1}][0:{max_w - 1}];
  reg [1:0]  w_resp [0:{nsrc - 1}][0:{max_w - 1}];

  reg [31:0] r_addr [0:{nsrc - 1}][0:{max_r - 1}];
  reg [3:0]  r_id   [0:{nsrc - 1}][0:{max_r - 1}];
  reg [7:0]  r_len  [0:{nsrc - 1}][0:{max_r - 1}];
  reg [2:0]  r_size [0:{nsrc - 1}][0:{max_r - 1}];
  reg [1:0]  r_burst[0:{nsrc - 1}][0:{max_r - 1}];
  reg [1:0]  r_resp [0:{nsrc - 1}][0:{max_r - 1}];

  function [7:0] byte_of;
    input [31:0] addr;
    begin
      byte_of = ((addr[7:0] * 8'd37) ^ addr[15:8] ^ addr[23:16] ^ 8'hA5);
    end
  endfunction

  function [{src_bits - 1}:0] fill_word_src;
    input [31:0] base_addr;
    integer b;
    reg [{src_bits - 1}:0] tmp;
    begin
      tmp = 0;
      for (b = 0; b < {src_bytes}; b = b + 1)
        tmp[b*8 +: 8] = byte_of(base_addr + b);
      fill_word_src = tmp;
    end
  endfunction

  function [{src_bytes - 1}:0] make_strb_src;
    input integer off;
    input integer nbytes;
    integer b;
    reg [{src_bytes - 1}:0] tmp;
    begin
      tmp = 0;
      for (b = 0; b < {src_bytes}; b = b + 1)
        if (b >= off && b < off + nbytes)
          tmp[b] = 1'b1;
      make_strb_src = tmp;
    end
  endfunction

  function [{tgt_bits - 1}:0] fill_word_tgt;
    input [31:0] base_addr;
    integer b;
    reg [{tgt_bits - 1}:0] tmp;
    begin
      tmp = 0;
      for (b = 0; b < {tgt_bytes}; b = b + 1)
        tmp[b*8 +: 8] = byte_of(base_addr + b);
      fill_word_tgt = tmp;
    end
  endfunction

  reg release_open, r_release_open, bp_enable, b_released_one;
  integer t_live_w, t_live_r, peak_live_w, peak_live_r, peak_live_total;
  integer {", ".join(f"s{s}_b_done" for s in range(nsrc))};
  integer {", ".join(f"s{s}_r_done" for s in range(nsrc))};
  integer {", ".join(f"s{s}_ar_idx" for s in range(nsrc))};
  integer tw_head, tw_tail, tw_wptr, tr_tail;
{timeout_ctrl}
{split_ctrl}
{boundary_ctrl}
{lf_ctrl}
{pool_ctrl}
{issue_helpers}
{all_src_blocks}

  // -------- Target t0 responder --------
  reg        tw_valid  [0:{t_cap_slots - 1}];
  reg        tw_wdone  [0:{t_cap_slots - 1}];
  reg [{t_id_w - 1}:0] tw_id [0:{t_cap_slots - 1}];
  reg [31:0] tw_addr   [0:{t_cap_slots - 1}];
  reg [7:0]  tw_len    [0:{t_cap_slots - 1}];
  reg [2:0]  tw_size   [0:{t_cap_slots - 1}];
  reg [1:0]  tw_burst  [0:{t_cap_slots - 1}];
  reg [1:0]  tw_resp   [0:{t_cap_slots - 1}];
  reg [7:0]  tw_beat   [0:{t_cap_slots - 1}];
  integer    merge_unalign_wrap_pass, merge_align_wrap_wide, merge_small_wrap_incr;

  reg        tr_valid  [0:{t_cap_slots - 1}];
  reg [{t_id_w - 1}:0] tr_id [0:{t_cap_slots - 1}];
  reg [31:0] tr_addr   [0:{t_cap_slots - 1}];
  reg [7:0]  tr_len    [0:{t_cap_slots - 1}];
  reg [2:0]  tr_size   [0:{t_cap_slots - 1}];
  reg [1:0]  tr_burst  [0:{t_cap_slots - 1}];
  reg [7:0]  tr_beat   [0:{t_cap_slots - 1}];

  // W beat queue (handles W arriving before AW, same cycle as AW, or after AW)
  reg [{tgt_bits - 1}:0]  wbuf_data [0:{wbuf_slots - 1}];
  reg [{tgt_bytes - 1}:0] wbuf_strb [0:{wbuf_slots - 1}];
  reg                     wbuf_last [0:{wbuf_slots - 1}];
  reg [{t_id_w - 1}:0]    wbuf_id   [0:{wbuf_slots - 1}];
  integer                 wbuf_head, wbuf_tail;

  integer simul_alloc_rel, hold_dwell, t_rr, b_pick, r_pick;
  integer i_t, j_t, lane_t, slot_k, found_b, found_r, older_same;
  reg [31:0] t_waddr, t_raddr, t_rcont, t_rbase;
  reg [7:0]  t_gbyte, t_ebyte;
  reg        t_alloc_now, t_rel_now;
  integer    b_cur_slot, r_cur_slot, bs_rel_phase;

  always @(posedge {t_clk}) begin
    if (!reset_n) begin
      tw_head <= 0; tw_tail <= 0; tw_wptr <= 0; tr_tail <= 0;
      wbuf_head <= 0; wbuf_tail <= 0;
      t_live_w <= 0; t_live_r <= 0;
      peak_live_w <= 0; peak_live_r <= 0; peak_live_total <= 0;
      simul_alloc_rel <= 0; hold_dwell <= 0; t_rr <= 0;
      merge_unalign_wrap_pass <= 0; merge_align_wrap_wide <= 0; merge_small_wrap_incr <= 0;
      release_open <= 1'b0; r_release_open <= 1'b0; bp_enable <= 1'b0;
      b_released_one <= 1'b0;
      b_cur_slot <= -1; r_cur_slot <= -1; bs_rel_phase <= -1;
      nl_t_t0_awready <= 1'b1; nl_t_t0_wready <= 1'b1; nl_t_t0_arready <= 1'b1;
      nl_t_t0_bvalid <= 1'b0; nl_t_t0_bid <= 0; nl_t_t0_bresp <= 0;
      nl_t_t0_rvalid <= 1'b0; nl_t_t0_rid <= 0; nl_t_t0_rdata <= 0;
      nl_t_t0_rresp <= 0; nl_t_t0_rlast <= 1'b0;
      for (i_t = 0; i_t < {t_cap_slots}; i_t = i_t + 1) begin
        tw_valid[i_t] <= 1'b0; tw_wdone[i_t] <= 1'b0;
        tr_valid[i_t] <= 1'b0;
      end
    end else begin
      t_alloc_now = (nl_t_t0_awvalid && nl_t_t0_awready) || (nl_t_t0_arvalid && nl_t_t0_arready);
      t_rel_now   = (nl_t_t0_bvalid && nl_t_t0_bready) || (nl_t_t0_rvalid && nl_t_t0_rready && nl_t_t0_rlast);
      if (t_alloc_now && t_rel_now) simul_alloc_rel <= simul_alloc_rel + 1;

      if (t_live_w > peak_live_w) peak_live_w <= t_live_w;
      if (t_live_r > peak_live_r) peak_live_r <= t_live_r;
      if (t_live_w + t_live_r > peak_live_total) peak_live_total <= t_live_w + t_live_r;
      if (t_live_w + t_live_r > {k}) begin
        $display("ASSERT_FAIL: target live %0d exceeded K=%0d", t_live_w + t_live_r, {k});
        $finish(1);
      end
      if (t_live_w > {hold_w_cap}) begin
        $display("ASSERT_FAIL: split write live %0d exceeded W=%0d", t_live_w, {hold_w_cap});
        $finish(1);
      end
      if (t_live_r > {hold_r_cap}) begin
        $display("ASSERT_FAIL: split read live %0d exceeded R=%0d", t_live_r, {hold_r_cap});
        $finish(1);
      end

      if ({1 if mode not in ('split', 'boundary_standard', 'local_fairness') else 0} &&
          !release_open && (t_live_w + t_live_r >= {hold_total})) begin
        if (hold_dwell < 20) hold_dwell <= hold_dwell + 1;
        else begin
          release_open <= 1'b1;
          bp_enable <= 1'b1;
        end
      end
      if ({1 if mode == 'split' else 0} && (split_phase >= {2 if spec['separate'] else 3})) begin
        bp_enable <= 1'b1;
      end
      if ({1 if mode == 'boundary_standard' else 0} && (bs_phase >= 12)) begin
        bp_enable <= 1'b1;
      end
      if (pool_stage >= 4 && !r_release_open && t_live_r >= 8) begin
        r_release_open <= 1'b1;
      end

      // Accept AW
      if (nl_t_t0_awvalid && nl_t_t0_awready) begin
        tw_valid[tw_tail] <= 1'b1;
        tw_wdone[tw_tail] <= 1'b0;
        tw_id[tw_tail]    <= nl_t_t0_awid;
        tw_addr[tw_tail]  <= nl_t_t0_awaddr;
        tw_len[tw_tail]   <= nl_t_t0_awlen;
        tw_size[tw_tail]  <= nl_t_t0_awsize;
        tw_burst[tw_tail] <= nl_t_t0_awburst;
        tw_resp[tw_tail]  <= nl_t_t0_awaddr[20] ? 2'd2 : 2'd0;
        tw_beat[tw_tail]  <= 0;
        tw_tail <= (tw_tail + 1) % {t_cap_slots};
      end

      // Accept W into ring buffer
      if (nl_t_t0_wvalid && nl_t_t0_wready) begin
        wbuf_data[wbuf_tail] <= nl_t_t0_wdata;
        wbuf_strb[wbuf_tail] <= nl_t_t0_wstrb;
        wbuf_last[wbuf_tail] <= nl_t_t0_wlast;
        wbuf_id[wbuf_tail]   <= {"nl_t_t0_wid" if has_wid else "0"};
        wbuf_tail <= (wbuf_tail + 1) % {wbuf_slots};
      end

      // Pair queued W beat with queued AW burst (handles W-before-AW, same-cycle, and W-after-AW)
      if (tw_wptr != tw_tail && wbuf_head != wbuf_tail) begin
{wid_check}
        if (tw_burst[tw_wptr] == 2'd2) begin
          t_rcont = (tw_len[tw_wptr] + 1) * (1 << tw_size[tw_wptr]);
          t_rbase = tw_addr[tw_wptr] & ~(t_rcont - 1);
          t_waddr = t_rbase | ((tw_addr[tw_wptr] + tw_beat[tw_wptr] * (1 << tw_size[tw_wptr])) & (t_rcont - 1));
        end else begin
          t_waddr = tw_addr[tw_wptr] + tw_beat[tw_wptr] * (1 << tw_size[tw_wptr]);
        end
        for (lane_t = 0; lane_t < {tgt_bytes}; lane_t = lane_t + 1) begin
          if (wbuf_strb[wbuf_head][lane_t]) begin
            t_gbyte = (wbuf_data[wbuf_head] >> (lane_t * 8)) & 8'hFF;
            t_ebyte = byte_of((t_waddr & ~32'd{tgt_bytes - 1}) + lane_t);
            if (t_gbyte !== t_ebyte) begin
              $display("ASSERT_FAIL: target W data mismatch addr=%08x lane=%0d got=%02x exp=%02x",
                       t_waddr, lane_t, t_gbyte, t_ebyte);
              $finish(1);
            end
          end
        end
        if (wbuf_last[wbuf_head]) begin
          tw_wdone[tw_wptr] <= 1'b1;
          tw_wptr <= (tw_wptr + 1) % {t_cap_slots};
        end else begin
          tw_beat[tw_wptr] <= tw_beat[tw_wptr] + 1;
        end
        wbuf_head <= (wbuf_head + 1) % {wbuf_slots};
      end

      // Accept AR
      if (nl_t_t0_arvalid && nl_t_t0_arready) begin
        tr_valid[tr_tail] <= 1'b1;
        tr_id[tr_tail]    <= nl_t_t0_arid;
        tr_addr[tr_tail]  <= nl_t_t0_araddr;
        tr_len[tr_tail]   <= nl_t_t0_arlen;
        tr_size[tr_tail]  <= nl_t_t0_arsize;
        tr_burst[tr_tail] <= nl_t_t0_arburst;
        tr_beat[tr_tail]  <= 0;
        tr_tail <= (tr_tail + 1) % {t_cap_slots};
        if (nl_t_t0_arburst == 2'd2 && nl_t_t0_arsize == 3'd{src_bytes.bit_length() - 1} && nl_t_t0_arlen == 8'd7)
          merge_unalign_wrap_pass <= merge_unalign_wrap_pass + 1;
        if (nl_t_t0_arburst == 2'd2 && nl_t_t0_arsize == 3'd{tgt_bytes.bit_length() - 1} && nl_t_t0_arlen == 8'd1)
          merge_align_wrap_wide <= merge_align_wrap_wide + 1;
        if (nl_t_t0_arburst == 2'd1 && nl_t_t0_arsize == 3'd{tgt_bytes.bit_length() - 1} && nl_t_t0_arlen == 8'd0)
          merge_small_wrap_incr <= merge_small_wrap_incr + 1;
      end

      // Update live counts
      t_live_w <= t_live_w
                  + ((nl_t_t0_awvalid && nl_t_t0_awready) ? 1 : 0)
                  - ((nl_t_t0_bvalid && nl_t_t0_bready) ? 1 : 0);
      t_live_r <= t_live_r
                  + ((nl_t_t0_arvalid && nl_t_t0_arready) ? 1 : 0)
                  - ((nl_t_t0_rvalid && nl_t_t0_rready && nl_t_t0_rlast) ? 1 : 0);

      // Drive B
      if (nl_t_t0_bvalid && nl_t_t0_bready) begin
        tw_valid[b_cur_slot] <= 1'b0;
        nl_t_t0_bvalid <= 1'b0;
        b_cur_slot <= -1;
        if (pool_rel_one) b_released_one <= 1'b1;
      end else if (!nl_t_t0_bvalid && ({can_send_b_expr})) begin
        found_b = 0;
        b_pick = -1;
        if ({1 if mode == 'boundary_standard' else 0} && (bs_phase >= 1 && bs_phase <= 4)) begin
          if (tw_valid[bs_pick_w] && tw_wdone[bs_pick_w]) begin
            found_b = 1;
            b_pick = bs_pick_w;
            bs_rel_phase <= bs_phase;
          end
        end else if (pool_rel_one && !b_released_one) begin
          for (i_t = 0; i_t < {t_cap_slots}; i_t = i_t + 1) begin
            slot_k = (tw_head + i_t) % {t_cap_slots};
            if (!found_b && tw_valid[slot_k] && tw_wdone[slot_k]) begin
              older_same = 0;
              for (j_t = 0; j_t < {t_cap_slots}; j_t = j_t + 1) begin
                if (j_t != slot_k && tw_valid[j_t] && tw_id[j_t] == tw_id[slot_k])
                  older_same = older_same + 1;
              end
              if (older_same >= 1) begin
                found_b = 1;
                b_pick = slot_k;
              end
            end
          end
        end else begin
          for (i_t = {t_cap_slots} - 1; i_t >= 0; i_t = i_t - 1) begin
            slot_k = (tw_tail + i_t) % {t_cap_slots};
            if (!found_b && tw_valid[slot_k] && tw_wdone[slot_k]) begin
              older_same = 0;
              for (j_t = 0; j_t < i_t; j_t = j_t + 1) begin
                if (tw_valid[(tw_tail + j_t) % {t_cap_slots}] &&
                    tw_id[(tw_tail + j_t) % {t_cap_slots}] == tw_id[slot_k])
                  older_same = 1;
              end
              if (!older_same) begin
                found_b = 1;
                b_pick = slot_k;
              end
            end
          end
        end
        if (found_b) begin
          nl_t_t0_bvalid <= 1'b1;
          nl_t_t0_bid    <= tw_id[b_pick];
          nl_t_t0_bresp  <= tw_resp[b_pick];
          b_cur_slot     <= b_pick;
        end
      end

      // Drive R
      if (nl_t_t0_rvalid && nl_t_t0_rready) begin
        if (nl_t_t0_rlast) begin
          tr_valid[r_cur_slot] <= 1'b0;
        end else begin
          tr_beat[r_cur_slot] <= tr_beat[r_cur_slot] + 1;
        end
        nl_t_t0_rvalid <= 1'b0;
        r_cur_slot <= -1;
        t_rr <= (t_rr + 1) % {t_cap_slots};
      end else if (!nl_t_t0_rvalid && ({can_send_r_expr})) begin
        found_r = 0;
        r_pick = -1;
        if ({1 if mode == 'boundary_standard' else 0} && (bs_phase >= 8 && bs_phase <= 11)) begin
          if (tr_valid[bs_pick_r]) begin
            found_r = 1;
            r_pick = bs_pick_r;
            bs_rel_phase <= bs_phase;
          end
        end else begin
          for (i_t = 0; i_t < {t_cap_slots}; i_t = i_t + 1) begin
            slot_k = (tr_tail + {t_cap_slots} - 1 - ((t_rr + i_t) % {t_cap_slots})) % {t_cap_slots};
            if (!found_r && tr_valid[slot_k]) begin
              older_same = 0;
              for (j_t = 0; j_t < {t_cap_slots}; j_t = j_t + 1) begin
                if ((tr_tail + j_t) % {t_cap_slots} == slot_k)
                  j_t = {t_cap_slots};
                else if (tr_valid[(tr_tail + j_t) % {t_cap_slots}] &&
                         tr_id[(tr_tail + j_t) % {t_cap_slots}] == tr_id[slot_k])
                  older_same = 1;
              end
              if (!older_same) begin
                found_r = 1;
                r_pick = slot_k;
              end
            end
          end
        end
        if (found_r) begin
          t_raddr = tr_addr[r_pick];
          if (tr_burst[r_pick] == 2'd2) begin
            t_rcont = (tr_len[r_pick] + 1) * (1 << tr_size[r_pick]);
            t_rbase = t_raddr & ~(t_rcont - 1);
            t_raddr = t_rbase | ((t_raddr + tr_beat[r_pick] * (1 << tr_size[r_pick])) & (t_rcont - 1));
          end else begin
            t_raddr = t_raddr + tr_beat[r_pick] * (1 << tr_size[r_pick]);
          end
          nl_t_t0_rvalid <= 1'b1;
          nl_t_t0_rid    <= tr_id[r_pick];
          nl_t_t0_rdata  <= fill_word_tgt(t_raddr & ~32'd{tgt_bytes - 1});
          nl_t_t0_rresp  <= 2'd0;
          nl_t_t0_rlast  <= (tr_beat[r_pick] == tr_len[r_pick]);
          r_cur_slot     <= r_pick;
        end
      end
    end
  end

{clk_gen}

  integer cyc;
  initial begin
{rom_init("w", w_ops)}
{rom_init("r", r_ops)}
    reset_n = 1'b0;
    repeat (6) @(posedge {src_clk});
    reset_n = 1'b1;
    cyc = 0;
    while (({b_done_sum} < {total_w_expected} || {r_done_sum} < {total_r_expected}) && cyc < 12000) begin
      @(posedge {src_clk});
      cyc = cyc + 1;
    end
    if ({b_done_sum} != {total_w_expected} || {r_done_sum} != {total_r_expected}) begin
      $display("ASSERT_FAIL: timeout waiting for completion w=%0d/%0d r=%0d/%0d live_w=%0d live_r=%0d peak=%0d",
               {b_done_sum}, {total_w_expected}, {r_done_sum}, {total_r_expected},
               t_live_w, t_live_r, peak_live_total);
      $finish(1);
    end
    repeat (4) @(posedge {src_clk});
{extra_checks}
    $display("CAPACITY_PASS case={spec['mode']} k={k} cycles=%0d peak_total=%0d peak_w=%0d peak_r=%0d simul=%0d",
             cyc, peak_live_total, peak_live_w, peak_live_r, simul_alloc_rel);
    $finish(0);
  end
endmodule
"""


def render_outlet_fairness_tb(component, ilv):
    """Render a standalone K=32 axi4_outlet testbench for local-vs-target read fairness."""
    decls = []
    conns = []
    for p in component["ports"]:
        pname, w = p["name"], p["width"]
        kind = "reg" if p["input"] else "wire"
        init = " = 0" if kind == "reg" else ""
        span = f"[{w - 1}:0] " if w > 1 else ""
        decls.append(f"  {kind} {span}{pname}{init};")
        conns.append(f".{pname}({pname})")

    # Stimulus:
    # Phase 1 (0..39): 4 rejected reads (ids 0..3), then 8 valid target reads (ids 4..7), then
    # 28 continuous rejected reads (ids 0..3) so any_local stays high every cycle while target R
    # beats wait. Alternating turns must complete all 8 target reads before rejected reads drain.
    # Phase 2 (40..43): back-to-back rejected and valid target reads on the same ID (id 0).
    ops = []
    for i in range(4):
        ops.append((0x8000 + i * 16, i & 3, 1, 1))
    for j in range(8):
        ops.append((0x0100 + j * 16, 4 + (j & 3), 1, 0))
    for i in range(28):
        ops.append((0x8100 + i * 16, i & 3, 1, 1))
    ops.append((0x8400, 0, 3, 1))
    ops.append((0x0200, 0, 1, 0))
    ops.append((0x8440, 0, 1, 1))
    ops.append((0x0240, 0, 1, 0))

    rom_lines = "\n".join(
        f"    op_addr[{i}] = 32'h{a:08x}; op_id[{i}] = 3'd{aid}; op_len[{i}] = 4'd{ln}; op_rej[{i}] = 1'b{rj};"
        for i, (a, aid, ln, rj) in enumerate(ops)
    )
    total = len(ops)
    return f"""`timescale 1ns/1ps
module tb;
{chr(10).join(decls)}

  {component['module']} dut({", ".join(conns)});

  always #5 nl_clk = ~nl_clk;

  reg [31:0] op_addr [0:{total - 1}];
  reg [2:0]  op_id   [0:{total - 1}];
  reg [3:0]  op_len  [0:{total - 1}];
  reg        op_rej  [0:{total - 1}];

  // Per-ID expected response FIFOs
  reg [31:0] exp_addr [0:7][0:63];
  reg [3:0]  exp_len  [0:7][0:63];
  reg        exp_rej  [0:7][0:63];
  integer    exp_head [0:7], exp_tail [0:7], exp_beat [0:7];

  // Target AR->R FIFO (zero-bubble responder)
  reg [2:0]  tar_id   [0:63];
  reg [15:0] tar_addr [0:63];
  reg [3:0]  tar_len  [0:63];
  integer    tar_head, tar_tail;
  reg [3:0]  tar_beat;

  integer req_idx, rsp_done, p1_rej_done, p1_tgt_done;
  integer rej_at_tgt_first, rej_at_tgt_all;
  reg     tgt_first_seen, tgt_all_seen;
  integer k_i, rid_i;
  reg [31:0] exp_word;

  wire p1_done = (rsp_done >= 40);
  wire can_issue = (req_idx < 40) || (p1_done && req_idx < {total});

  always @* begin
    nl_axi_rvalid = (tar_head != tar_tail);
    nl_axi_rid    = tar_id[tar_head & 63];
    nl_axi_rdata  = 32'h5A00_0000 | ({{13'd0, tar_id[tar_head & 63]}} << 16) |
                    {{16'd0, tar_addr[tar_head & 63]}} + {{26'd0, tar_beat, 2'b00}};
    nl_axi_rresp  = 2'd0;
    nl_axi_rlast  = (tar_beat == tar_len[tar_head & 63]);
  end

  always @(posedge nl_clk) begin
    if (!nl_reset_n) begin
      req_idx <= 0; rsp_done <= 0; p1_rej_done <= 0; p1_tgt_done <= 0;
      rej_at_tgt_first <= 999; rej_at_tgt_all <= 999;
      tgt_first_seen <= 1'b0; tgt_all_seen <= 1'b0;
      tar_head <= 0; tar_tail <= 0; tar_beat <= 0;
      nl_wreq_valid <= 1'b0; nl_axi_awready <= 1'b1; nl_axi_wready <= 1'b1;
      nl_axi_bvalid <= 1'b0; nl_wrsp_ready <= 1'b1;
      nl_axi_arready <= 1'b1; nl_rrsp_ready <= 1'b1;
      nl_rreq_valid <= 1'b0; nl_rreq_write <= 1'b0; nl_rreq_protection <= 3'd0;
      nl_rreq_size <= 3'd2; nl_rreq_burst <= 2'd1; nl_rreq_cache <= 4'b0011;
      nl_rreq_source <= 1'b1; nl_rreq_count <= 6'd4; nl_rreq_ends <= 1'b0;
      nl_rreq_wrap_end <= 1'b0; nl_rreq_error <= 1'b0;
      nl_rreq_first <= 1'b1; nl_rreq_last <= 1'b1;
      nl_rreq_data <= 32'd0; nl_rreq_be <= 4'd0;
      for (k_i = 0; k_i < 8; k_i = k_i + 1) begin
        exp_head[k_i] <= 0; exp_tail[k_i] <= 0; exp_beat[k_i] <= 0;
      end
    end else begin
      // Request driver (1 request per cycle whenever ready)
      if (nl_rreq_valid && nl_rreq_ready) begin
        exp_addr[nl_rreq_id][exp_tail[nl_rreq_id] & 63] <= nl_rreq_address;
        exp_len[nl_rreq_id][exp_tail[nl_rreq_id] & 63]  <= nl_rreq_length;
        exp_rej[nl_rreq_id][exp_tail[nl_rreq_id] & 63]  <= op_rej[req_idx];
        exp_tail[nl_rreq_id] <= exp_tail[nl_rreq_id] + 1;
        if (req_idx + 1 < 40 || (p1_done && req_idx + 1 < {total})) begin
          nl_rreq_valid   <= 1'b1;
          nl_rreq_address <= op_addr[req_idx + 1];
          nl_rreq_id      <= op_id[req_idx + 1];
          nl_rreq_length  <= op_len[req_idx + 1];
        end else begin
          nl_rreq_valid <= 1'b0;
        end
        req_idx <= req_idx + 1;
      end else if (!nl_rreq_valid && can_issue) begin
        nl_rreq_valid   <= 1'b1;
        nl_rreq_address <= op_addr[req_idx];
        nl_rreq_id      <= op_id[req_idx];
        nl_rreq_length  <= op_len[req_idx];
      end

      // Target AR receiver
      if (nl_axi_arvalid && nl_axi_arready) begin
        if (nl_axi_araddr >= 16'h8000) begin
          $display("ASSERT_FAIL: outlet ilv={ilv} leaked rejected read to AR addr=%04x", nl_axi_araddr);
          $finish(1);
        end
        tar_id[tar_tail & 63]   <= nl_axi_arid;
        tar_addr[tar_tail & 63] <= nl_axi_araddr;
        tar_len[tar_tail & 63]  <= nl_axi_arlen;
        tar_tail <= tar_tail + 1;
      end

      // Target R advance
      if (nl_axi_rvalid && nl_axi_rready) begin
        if (nl_axi_rlast) begin
          tar_head <= tar_head + 1;
          tar_beat <= 0;
        end else begin
          tar_beat <= tar_beat + 1;
        end
      end

      // Response scoreboard
      if (nl_rrsp_valid && nl_rrsp_ready) begin
        rid_i = nl_rrsp_id;
        if (exp_head[rid_i] >= exp_tail[rid_i]) begin
          $display("ASSERT_FAIL: outlet ilv={ilv} unexpected rrsp id=%0d", rid_i);
          $finish(1);
        end
        if (exp_rej[rid_i][exp_head[rid_i] & 63]) begin
          if (nl_rrsp_result !== 2'd1 || nl_rrsp_data !== 32'd0) begin
            $display("ASSERT_FAIL: outlet ilv={ilv} local read bad resp=%0d data=%08x id=%0d",
                     nl_rrsp_result, nl_rrsp_data, rid_i);
            $finish(1);
          end
        end else begin
          exp_word = 32'h5A00_0000 | (rid_i << 16) |
                     (exp_addr[rid_i][exp_head[rid_i] & 63] & 32'hFFFF) + (exp_beat[rid_i] << 2);
          if (nl_rrsp_result !== 2'd0 || nl_rrsp_data !== exp_word) begin
            $display("ASSERT_FAIL: outlet ilv={ilv} target read mismatch id=%0d resp=%0d got=%08x exp=%08x",
                     rid_i, nl_rrsp_result, nl_rrsp_data, exp_word);
            $finish(1);
          end
        end
        if (nl_rrsp_last !== (exp_beat[rid_i] == exp_len[rid_i][exp_head[rid_i] & 63])) begin
          $display("ASSERT_FAIL: outlet ilv={ilv} rlast mismatch id=%0d beat=%0d len=%0d",
                   rid_i, exp_beat[rid_i], exp_len[rid_i][exp_head[rid_i] & 63]);
          $finish(1);
        end
        if (nl_rrsp_last) begin
          exp_head[rid_i] <= exp_head[rid_i] + 1;
          exp_beat[rid_i] <= 0;
          rsp_done <= rsp_done + 1;
          if (rsp_done < 40) begin
            if (exp_rej[rid_i][exp_head[rid_i] & 63]) begin
              p1_rej_done <= p1_rej_done + 1;
            end else begin
              p1_tgt_done <= p1_tgt_done + 1;
              if (!tgt_first_seen) begin
                tgt_first_seen <= 1'b1;
                rej_at_tgt_first <= p1_rej_done;
              end
              if (p1_tgt_done + 1 == 8 && !tgt_all_seen) begin
                tgt_all_seen <= 1'b1;
                rej_at_tgt_all <= p1_rej_done;
              end
            end
          end
        end else begin
          exp_beat[rid_i] <= exp_beat[rid_i] + 1;
        end
      end
    end
  end

  integer cyc;
  initial begin
{rom_lines}
    nl_reset_n = 1'b0;
    repeat (6) @(posedge nl_clk);
    nl_reset_n = 1'b1;
    cyc = 0;
    while (rsp_done < {total} && cyc < 4000) begin
      @(posedge nl_clk);
      cyc = cyc + 1;
    end
    if (rsp_done != {total}) begin
      $display("ASSERT_FAIL: outlet ilv={ilv} timeout rsp_done=%0d/{total}", rsp_done);
      $finish(1);
    end
    if (!tgt_first_seen || rej_at_tgt_first > 6) begin
      $display("ASSERT_FAIL: outlet ilv={ilv} target read starved first seen=%0d rej_done=%0d",
               tgt_first_seen, rej_at_tgt_first);
      $finish(1);
    end
    if (!tgt_all_seen || rej_at_tgt_all > 18) begin
      $display("ASSERT_FAIL: outlet ilv={ilv} target read burst starved all seen=%0d rej_done=%0d",
               tgt_all_seen, rej_at_tgt_all);
      $finish(1);
    end
    $display("CAPACITY_PASS case=outlet_fairness ilv={ilv} cycles=%0d rej_first=%0d rej_all=%0d",
             cyc, rej_at_tgt_first, rej_at_tgt_all);
    $finish(0);
  end
endmodule
"""


def run_outlet_local_vs_target_fairness(fixture, work, sim, sim_config):
    """Run direct K=32 axi4_outlet local-vs-target fairness in both interleave modes."""
    for ilv in (1, 0):
        sub = work / f"outlet_ilv{ilv}"
        sub.mkdir(parents=True, exist_ok=True)
        gen = subprocess.run(
            [
                str(fixture.resolve()), "target_capacity_formal", str(sub),
                "--param", "capacity=32", "--param", "windowed=1",
                "--param", f"interleave={ilv}", "--param", "id_bits=3",
                "--param", "data_bits=32", "--param", "packet_len_bits=4",
            ],
            capture_output=True, text=True, timeout=120, check=False,
        )
        assert gen.returncode == 0, f"fixture ilv={ilv} failed: {gen.stderr}\n{gen.stdout}"
        component = json.loads((sub / "ports.json").read_text(encoding="utf-8"))[0]
        (sub / "tb.sv").write_text(render_outlet_fairness_tb(component, ilv), encoding="utf-8")
        res = sim_engine.Simulation(sub, "network.v", engine=sim, config=sim_config,
                                    success=("CAPACITY_PASS",)).run()
        print(f"[local_fairness/outlet_ilv{ilv}] rc={res.returncode}\n{res.stdout}", flush=True)
        if res.returncode != 0:
            if res.stderr:
                print(res.stderr[-2000:], file=sys.stderr, flush=True)
            return res.returncode
    return 0


def render_outlet_edge_ilv_tb(component):
    """Direct compact outlet bench: refused W, ar_block, early/missed RLAST, cut stall, timeout."""
    decls, conns = [], []
    for p in component["ports"]:
        pname, w = p["name"], p["width"]
        kind = "reg" if p["input"] else "wire"
        init = " = 0" if kind == "reg" else ""
        span = f"[{w - 1}:0] " if w > 1 else ""
        decls.append(f"  {kind} {span}{pname}{init};")
        conns.append(f".{pname}({pname})")
    return f"""`timescale 1ns/1ps
module tb;
{chr(10).join(decls)}
  {component['module']} dut({", ".join(conns)});
  always #5 nl_clk = ~nl_clk;

  integer rrsp_cnt, wrsp_cnt, ar_cnt, aw_cnt, w_cnt, cyc;
  reg [31:0] last_rrsp_data;
  reg [1:0]  last_rrsp_res, last_wrsp_res;
  reg [2:0]  last_rrsp_id, last_wrsp_id;
  reg        last_rrsp_first, last_rrsp_last;
  reg [2:0]  ar_ids [0:15];
  reg [15:0] ar_addrs [0:15];

  task step;
    begin
      @(posedge nl_clk);
      #1;
      cyc = cyc + 1;
      if (nl_axi_arvalid && nl_axi_arready) begin
        ar_ids[ar_cnt & 15] = nl_axi_arid;
        ar_addrs[ar_cnt & 15] = nl_axi_araddr;
        ar_cnt = ar_cnt + 1;
      end
      if (nl_axi_awvalid && nl_axi_awready) aw_cnt = aw_cnt + 1;
      if (nl_axi_wvalid && nl_axi_wready) w_cnt = w_cnt + 1;
      if (nl_rrsp_valid && nl_rrsp_ready) begin
        rrsp_cnt = rrsp_cnt + 1;
        last_rrsp_data = nl_rrsp_data;
        last_rrsp_res = nl_rrsp_result;
        last_rrsp_id = nl_rrsp_id;
        last_rrsp_first = nl_rrsp_first;
        last_rrsp_last = nl_rrsp_last;
      end
      if (nl_wrsp_valid && nl_wrsp_ready) begin
        wrsp_cnt = wrsp_cnt + 1;
        last_wrsp_res = nl_wrsp_result;
        last_wrsp_id = nl_wrsp_id;
      end
    end
  endtask

  task send_r;
    input [31:0] addr; input [2:0] rid; input [3:0] len;
    integer guard;
    begin
      nl_rreq_valid = 1'b1; nl_rreq_write = 1'b0;
      nl_rreq_address = addr; nl_rreq_id = rid; nl_rreq_length = len;
      nl_rreq_size = 3'd2; nl_rreq_burst = 2'd1; nl_rreq_cache = 4'b0011;
      nl_rreq_protection = 3'd0; nl_rreq_source = 1'b1; nl_rreq_count = 6'd4;
      nl_rreq_first = 1'b1; nl_rreq_last = 1'b1; nl_rreq_error = 1'b0;
      guard = 0;
      while (!nl_rreq_ready && guard < 40) begin step; guard = guard + 1; end
      if (!nl_rreq_ready) begin $display("ASSERT_FAIL: edge send_r stall"); $finish(1); end
      step;
      nl_rreq_valid = 1'b0;
    end
  endtask

  task send_w1;
    input [31:0] addr; input [2:0] wid; input [31:0] data;
    integer guard;
    begin
      nl_wreq_valid = 1'b1; nl_wreq_write = 1'b1;
      nl_wreq_address = addr; nl_wreq_id = wid; nl_wreq_length = 4'd0;
      nl_wreq_size = 3'd2; nl_wreq_burst = 2'd1; nl_wreq_cache = 4'b0011;
      nl_wreq_protection = 3'd0; nl_wreq_source = 1'b0; nl_wreq_count = 6'd4;
      nl_wreq_data = data; nl_wreq_be = 4'hF;
      nl_wreq_first = 1'b1; nl_wreq_last = 1'b1; nl_wreq_error = 1'b0;
      guard = 0;
      while (!nl_wreq_ready && guard < 40) begin step; guard = guard + 1; end
      if (!nl_wreq_ready) begin $display("ASSERT_FAIL: edge send_w1 stall"); $finish(1); end
      step;
      nl_wreq_valid = 1'b0;
    end
  endtask

  task push_r;
    input [2:0] rid; input [31:0] data; input rlast;
    integer guard;
    begin
      nl_axi_rvalid = 1'b1; nl_axi_rid = rid; nl_axi_rdata = data;
      nl_axi_rresp = 2'd0; nl_axi_rlast = rlast;
      guard = 0;
      while (!nl_axi_rready && guard < 40) begin step; guard = guard + 1; end
      if (!nl_axi_rready) begin $display("ASSERT_FAIL: edge push_r stall"); $finish(1); end
      step;
      nl_axi_rvalid = 1'b0;
    end
  endtask

  reg saved_cut;
  reg [2:0] saved_id;
  integer k;

  initial begin
    nl_reset_n = 1'b0;
    nl_axi_arready = 1'b1; nl_axi_awready = 1'b1; nl_axi_wready = 1'b1;
    nl_rrsp_ready = 1'b1; nl_wrsp_ready = 1'b1;
    rrsp_cnt = 0; wrsp_cnt = 0; ar_cnt = 0; aw_cnt = 0; w_cnt = 0; cyc = 0;
    repeat (4) @(posedge nl_clk); #1;
    nl_reset_n = 1'b1;
    step;

    // 1. Single-beat refused write -> DECERR without AW/W.
    send_w1(32'h0000_9000, 3'd3, 32'hDEAD_BEEF);
    repeat (4) step;
    if (aw_cnt != 0 || w_cnt != 0 || wrsp_cnt != 1 || last_wrsp_res != 2'd1 || last_wrsp_id != 3'd3) begin
      $display("ASSERT_FAIL: edge refused write aw=%0d w=%0d wrsp=%0d res=%0d", aw_cnt, w_cnt, wrsp_cnt, last_wrsp_res);
      $finish(1);
    end

    // 2. Interleave ar_block: local miss on ID 1 blocks younger AR on ID 1 while allowing ID 2 AR.
    nl_rrsp_ready = 1'b0;
    send_r(32'h0000_9000, 3'd1, 4'd1); // local miss ID 1 (2 beats)
    send_r(32'h0000_0100, 3'd2, 4'd0); // native ID 2 -> must issue AR immediately
    repeat (3) step;
    if (ar_cnt != 1 || ar_ids[0] != 3'd2) begin
      $display("ASSERT_FAIL: edge ilv ar_block blocked diff-key ID2 ar_cnt=%0d", ar_cnt);
      $finish(1);
    end
    send_r(32'h0000_0200, 3'd1, 4'd0); // native ID 1 -> must wait for older local miss ID 1
    repeat (3) step;
    if (ar_cnt != 1) begin
      $display("ASSERT_FAIL: edge ilv ar_block leaked same-key ID1 AR ar_cnt=%0d", ar_cnt);
      $finish(1);
    end
    nl_rrsp_ready = 1'b1;
    push_r(3'd2, 32'h2222_0001, 1'b1);
    repeat (8) step;
    if (ar_cnt != 2 || ar_ids[1] != 3'd1) begin
      $display("ASSERT_FAIL: edge ilv ID1 AR did not issue after local miss ar_cnt=%0d", ar_cnt);
      $finish(1);
    end
    push_r(3'd1, 32'h1111_0001, 1'b1);
    repeat (4) step;

    // 3. Early RLAST on 2-beat read -> SLVERR on beat 0; missed RLAST on 1-beat read -> SLVERR.
    send_r(32'h0000_0300, 3'd4, 4'd1); // 2 beats expected
    repeat (2) step;
    push_r(3'd4, 32'h4444_0001, 1'b1); // early RLAST on beat 0 -> fault!
    repeat (3) step;
    if (last_rrsp_res != 2'd2 || last_rrsp_id != 3'd4 || last_rrsp_last != 1'b0) begin
      $display("ASSERT_FAIL: edge early RLAST res=%0d id=%0d last=%0d", last_rrsp_res, last_rrsp_id, last_rrsp_last);
      $finish(1);
    end
    push_r(3'd4, 32'h4444_0002, 1'b1); // beat 1 finishes cleanly
    repeat (3) step;
    send_r(32'h0000_0340, 3'd5, 4'd0); // 1 beat expected
    repeat (2) step;
    push_r(3'd5, 32'h5555_0001, 1'b0); // missed RLAST -> fault, still retires on expected tail!
    repeat (3) step;
    if (last_rrsp_res != 2'd2 || last_rrsp_id != 3'd5 || last_rrsp_last != 1'b1) begin
      $display("ASSERT_FAIL: edge missed RLAST res=%0d id=%0d last=%0d", last_rrsp_res, last_rrsp_id, last_rrsp_last);
      $finish(1);
    end

    // 4. Cut stall lock + upstream stall > timeout after final native tail (NO false timeout!).
    send_r(32'h0000_0400, 3'd6, 4'd1); // 2-beat native read
    send_w1(32'h0000_0440, 3'd6, 32'hAAAA_BBBB);
    repeat (4) step;
    nl_rrsp_ready = 1'b0;
    nl_wrsp_ready = 1'b0;
    push_r(3'd6, 32'h6666_0001, 1'b0);
    // Drive B so B competes on shared response output and triggers cut.
    nl_axi_bvalid = 1'b1; nl_axi_bid = 3'd6; nl_axi_bresp = 2'd0;
    while (!nl_axi_bready) step;
    step;
    nl_axi_bvalid = 1'b0;
    repeat (2) step;
    if (nl_rrsp_valid) begin
      saved_cut = nl_hint_cut;
      saved_id = nl_rrsp_id;
      // Arrive 2nd R beat (tail) while output is stalled -> cut & id must stay frozen!
      push_r(3'd6, 32'h6666_0002, 1'b1);
      if (!nl_rrsp_valid || nl_hint_cut !== saved_cut || nl_rrsp_id !== saved_id) begin
        $display("ASSERT_FAIL: edge cut/id changed during stall cut=%0d/%0d", nl_hint_cut, saved_cut);
        $finish(1);
      end
    end else begin
      push_r(3'd6, 32'h6666_0002, 1'b1);
    end
    // Hold upstream stalled for 24 cycles (> timeout_cycles=16) with final native tail already in H:
    // r_owed == 0, so timed_out MUST remain 0!
    repeat (24) step;
    if (nl_status_timed_out !== 1'b0) begin
      $display("ASSERT_FAIL: edge false timeout while upstream stalled after final native tail");
      $finish(1);
    end
    nl_rrsp_ready = 1'b1; nl_wrsp_ready = 1'b1;
    repeat (8) step;

    // 5. Partial native read received before timeout -> local_active takeover + held-AR after failed.
    nl_axi_arready = 1'b1;
    send_r(32'h0000_0500, 3'd7, 4'd1); // 2-beat read
    repeat (2) step;
    push_r(3'd7, 32'h7777_0001, 1'b0); // beat 0 OK
    // Now stall AR for a second read so AR is held across timeout expiry!
    nl_axi_arready = 1'b0;
    send_r(32'h0000_0540, 3'd0, 4'd0);
    rrsp_cnt = 0;
    repeat (36) step;
    if (nl_status_timed_out !== 1'b1) begin
      $display("ASSERT_FAIL: edge partial read timeout did not fire");
      $finish(1);
    end
    if (rrsp_cnt < 2 || last_rrsp_res != 2'd2 || last_rrsp_last != 1'b1) begin
      $display("ASSERT_FAIL: edge partial takeover bad cnt=%0d res=%0d last=%0d", rrsp_cnt, last_rrsp_res, last_rrsp_last);
      $finish(1);
    end
    // Release held AR after failed -> must cleanly complete without hanging.
    nl_axi_arready = 1'b1;
    repeat (6) step;
    if (nl_axi_arvalid !== 1'b0) begin
      $display("ASSERT_FAIL: edge held AR did not clear after handshake");
      $finish(1);
    end
    $display("CAPACITY_PASS case=outlet_edge_ilv cycles=%0d", cyc);
    $finish(0);
  end
endmodule
"""


def render_outlet_edge_nonilv_report_tb(component):
    """Non-interleave global ar_block + report-only silent timeout expiry."""
    decls, conns = [], []
    for p in component["ports"]:
        pname, w = p["name"], p["width"]
        kind = "reg" if p["input"] else "wire"
        init = " = 0" if kind == "reg" else ""
        span = f"[{w - 1}:0] " if w > 1 else ""
        decls.append(f"  {kind} {span}{pname}{init};")
        conns.append(f".{pname}({pname})")
    return f"""`timescale 1ns/1ps
module tb;
{chr(10).join(decls)}
  {component['module']} dut({", ".join(conns)});
  always #5 nl_clk = ~nl_clk;
  integer ar_cnt, rrsp_cnt, cyc;
  task step;
    begin
      @(posedge nl_clk); #1; cyc = cyc + 1;
      if (nl_axi_arvalid && nl_axi_arready) ar_cnt = ar_cnt + 1;
      if (nl_rrsp_valid && nl_rrsp_ready) rrsp_cnt = rrsp_cnt + 1;
    end
  endtask
  task send_r;
    input [31:0] addr; input [2:0] rid; input [3:0] len;
    begin
      nl_rreq_valid = 1'b1; nl_rreq_write = 1'b0;
      nl_rreq_address = addr; nl_rreq_id = rid; nl_rreq_length = len;
      nl_rreq_size = 3'd2; nl_rreq_burst = 2'd1; nl_rreq_cache = 4'b0011;
      nl_rreq_protection = 3'd0; nl_rreq_source = 1'b1; nl_rreq_count = 6'd4;
      nl_rreq_first = 1'b1; nl_rreq_last = 1'b1; nl_rreq_error = 1'b0;
      while (!nl_rreq_ready) step;
      step;
      nl_rreq_valid = 1'b0;
    end
  endtask
  initial begin
    nl_reset_n = 1'b0; nl_axi_arready = 1'b1; nl_axi_awready = 1'b1; nl_axi_wready = 1'b1;
    nl_rrsp_ready = 1'b1; nl_wrsp_ready = 1'b1;
    ar_cnt = 0; rrsp_cnt = 0; cyc = 0;
    repeat (4) @(posedge nl_clk); #1;
    nl_reset_n = 1'b1; step;

    // 1. Non-interleave global ar_block: local miss ID 1 blocks even different-key ID 2 AR!
    nl_rrsp_ready = 1'b0;
    send_r(32'h0000_9000, 3'd1, 4'd0);
    send_r(32'h0000_0100, 3'd2, 4'd0);
    repeat (4) step;
    if (ar_cnt != 0) begin
      $display("ASSERT_FAIL: non-ilv global ar_block leaked diff-key AR ar_cnt=%0d", ar_cnt);
      $finish(1);
    end
    nl_rrsp_ready = 1'b1;
    repeat (4) step;
    if (ar_cnt != 1) begin
      $display("ASSERT_FAIL: non-ilv AR did not issue after local miss ar_cnt=%0d", ar_cnt);
      $finish(1);
    end

    // 2. Report-only timeout: let ID 2 expire silently -> timed_out=1 and NO extra rrsp!
    rrsp_cnt = 0;
    repeat (32) step;
    if (nl_status_timed_out !== 1'b1 || rrsp_cnt != 0) begin
      $display("ASSERT_FAIL: report-only timeout bad timed_out=%0d rrsp_cnt=%0d", nl_status_timed_out, rrsp_cnt);
      $finish(1);
    end
    $display("CAPACITY_PASS case=outlet_edge_nonilv_report cycles=%0d", cyc);
    $finish(0);
  end
endmodule
"""


def render_outlet_edge_order_tb(component):
    """Joint check: illegal RID fallback with row reuse & H tail, turn alternation, AR wake, timeout order."""
    decls, conns = [], []
    for p in component["ports"]:
        pname, w = p["name"], p["width"]
        kind = "reg" if p["input"] else "wire"
        init = " = 0" if kind == "reg" else ""
        span = f"[{w - 1}:0] " if w > 1 else ""
        decls.append(f"  {kind} {span}{pname}{init};")
        conns.append(f".{pname}({pname})")
    return f"""`timescale 1ns/1ps
module tb;
{chr(10).join(decls)}
  {component['module']} dut({", ".join(conns)});
  always #5 nl_clk = ~nl_clk;

  integer cyc, ar_cnt, rs;
  reg [2:0]  ar_ids [0:31];
  reg [2:0]  r_id   [0:63];
  reg [31:0] r_data [0:63];
  reg [1:0]  r_res  [0:63];
  reg        r_last [0:63];
  integer    r_cyc  [0:63];

  always @(posedge nl_clk) begin
    if (nl_reset_n) begin
      cyc = cyc + 1;
      if (nl_axi_arvalid && nl_axi_arready) begin
        ar_ids[ar_cnt & 31] = nl_axi_arid;
        ar_cnt = ar_cnt + 1;
      end
      if (nl_rrsp_valid && nl_rrsp_ready) begin
        r_id[rs & 63]   = nl_rrsp_id;
        r_data[rs & 63] = nl_rrsp_data;
        r_res[rs & 63]  = nl_rrsp_result;
        r_last[rs & 63] = nl_rrsp_last;
        r_cyc[rs & 63]  = cyc;
        rs = rs + 1;
      end
    end
  end

  task step;
    begin
      @(posedge nl_clk); #1;
    end
  endtask

  task send_r;
    input [31:0] addr; input [2:0] rid; input [3:0] len;
    integer guard;
    begin
      nl_rreq_valid = 1'b1; nl_rreq_write = 1'b0;
      nl_rreq_address = addr; nl_rreq_id = rid; nl_rreq_length = len;
      nl_rreq_size = 3'd2; nl_rreq_burst = 2'd1; nl_rreq_cache = 4'b0011;
      nl_rreq_protection = 3'd0; nl_rreq_source = 1'b1; nl_rreq_count = 6'd4;
      nl_rreq_first = 1'b1; nl_rreq_last = 1'b1; nl_rreq_error = 1'b0;
      guard = 0;
      while (!nl_rreq_ready && guard < 40) begin step; guard = guard + 1; end
      if (!nl_rreq_ready) begin $display("ASSERT_FAIL: order send_r stall"); $finish(1); end
      step;
      nl_rreq_valid = 1'b0;
    end
  endtask

  task push_r;
    input [2:0] rid; input [31:0] data; input rlast;
    integer guard;
    begin
      nl_axi_rvalid = 1'b1; nl_axi_rid = rid; nl_axi_rdata = data;
      nl_axi_rresp = 2'd0; nl_axi_rlast = rlast;
      guard = 0;
      while (!nl_axi_rready && guard < 40) begin step; guard = guard + 1; end
      if (!nl_axi_rready) begin $display("ASSERT_FAIL: order push_r stall"); $finish(1); end
      step;
      nl_axi_rvalid = 1'b0;
    end
  endtask

  task expect_r;
    input integer idx; input [2:0] eid; input [31:0] edata; input [1:0] eres; input elast;
    begin
      if (rs <= idx || r_id[idx & 63] !== eid || r_data[idx & 63] !== edata ||
          r_res[idx & 63] !== eres || r_last[idx & 63] !== elast) begin
        $display("ASSERT_FAIL: order idx=%0d rs=%0d got=%0d/%08x/%0d/%0d exp=%0d/%08x/%0d/%0d",
                 idx, rs, r_id[idx & 63], r_data[idx & 63], r_res[idx & 63], r_last[idx & 63],
                 eid, edata, eres, elast);
        $finish(1);
      end
    end
  endtask

  integer base_rs, base_ar, k;
  initial begin
    nl_reset_n = 1'b0; nl_axi_arready = 1'b1; nl_axi_awready = 1'b1; nl_axi_wready = 1'b1;
    nl_rrsp_ready = 1'b1; nl_wrsp_ready = 1'b1;
    cyc = 0; ar_cnt = 0; rs = 0;
    repeat (4) @(posedge nl_clk); #1;
    nl_reset_n = 1'b1; step;

    // 1. Interleaved illegal RID fallback with row reuse, H holding tail, same-key different lengths,
    //    and mismatched RLAST on beat 1.
    send_r(32'h0000_0100, 3'd2, 4'd0); // row 0 (1 beat)
    send_r(32'h0000_0200, 3'd0, 4'd0); // row 1 (1 beat, ahead=1)
    send_r(32'h0000_0300, 3'd0, 4'd1); // row 2 (2 beats, ahead=2)
    repeat (3) step;
    push_r(3'd2, 32'h2222_4242, 1'b1); // completes row 0 -> frees row 0
    repeat (5) step;
    expect_r(0, 3'd2, 32'h2222_4242, 2'd0, 1'b1);
    send_r(32'h0000_0400, 3'd0, 4'd0); // reuses row 0 (1 beat, ahead=2 > row 2's ahead=1)
    repeat (3) step;
    nl_rrsp_ready = 1'b0;
    push_r(3'd0, 32'h0000_1111, 1'b1); // row 1 tail enters H[0] while row 2 & row 0 wait
    step;
    push_r(3'd3, 32'hBADD_0BAD, 1'b0); // illegal RID 3 -> must hit row 2 (2-beat frontier, last=0!)
    nl_rrsp_ready = 1'b1;
    repeat (6) step;
    expect_r(1, 3'd0, 32'h0000_1111, 2'd0, 1'b1);
    expect_r(2, 3'd0, 32'h0000_0000, 2'd2, 1'b0);
    push_r(3'd0, 32'hCCCC_2222, 1'b0); // row 2 beat 1 with mismatched RLAST=0 -> SLVERR with last=1
    push_r(3'd0, 32'hDDDD_3333, 1'b1); // row 0 single beat -> OKAY with last=1
    repeat (6) step;
    expect_r(3, 3'd0, 32'h0000_0000, 2'd2, 1'b1);
    expect_r(4, 3'd0, 32'hDDDD_3333, 2'd0, 1'b1);

    // 2. Turn alternation with two native H words and one local miss active -> exact order 0, 2, 1.
    base_rs = rs;
    nl_rrsp_ready = 1'b0;
    send_r(32'h0000_0500, 3'd0, 4'd0);
    send_r(32'h0000_0600, 3'd1, 4'd0);
    repeat (3) step;
    push_r(3'd0, 32'h1234_5678, 1'b1);
    step;
    push_r(3'd1, 32'hABCD_5678, 1'b1);
    send_r(32'h0000_9000, 3'd2, 4'd0); // local miss loads into local_active behind H[0..1]
    repeat (5) step;
    nl_rrsp_ready = 1'b1;
    repeat (6) step;
    expect_r(base_rs + 0, 3'd0, 32'h1234_5678, 2'd0, 1'b1);
    expect_r(base_rs + 1, 3'd2, 32'h0000_0000, 2'd1, 1'b1);
    expect_r(base_rs + 2, 3'd1, 32'hABCD_5678, 2'd0, 1'b1);

    // 3. Interleaved AR non-blocking wake: ID 2 AR issues ahead of local miss ID 1 to wake slow ID 0,
    //    while local miss ID 1 still completes in global arrival order after older slow ID 0.
    base_rs = rs;
    base_ar = ar_cnt;
    send_r(32'h0000_0700, 3'd0, 4'd0); // slow native ID 0
    send_r(32'h0000_9100, 3'd1, 4'd0); // local miss ID 1
    send_r(32'h0000_0800, 3'd2, 4'd0); // native ID 2 -> must issue AR before slow ID 0 responds!
    repeat (5) step;
    if (ar_cnt != base_ar + 2 || ar_ids[base_ar & 31] !== 3'd0 || ar_ids[(base_ar + 1) & 31] !== 3'd2) begin
      $display("ASSERT_FAIL: order ID2 AR blocked by diff-key local miss ar_cnt=%0d base=%0d", ar_cnt, base_ar);
      $finish(1);
    end
    if (rs != base_rs) begin
      $display("ASSERT_FAIL: order local miss ID1 bypassed older slow native ID0 rs=%0d base=%0d", rs, base_rs);
      $finish(1);
    end
    // Seeing ID 2's AR wakes slow ID 0 first, then ID 2 answers.
    push_r(3'd0, 32'h0000_AAAA, 1'b1);
    repeat (3) step;
    push_r(3'd2, 32'h0000_BBBB, 1'b1);
    repeat (6) step;
    expect_r(base_rs + 0, 3'd0, 32'h0000_AAAA, 2'd0, 1'b1);
    expect_r(base_rs + 1, 3'd1, 32'h0000_0000, 2'd1, 1'b1);
    expect_r(base_rs + 2, 3'd2, 32'h0000_BBBB, 2'd0, 1'b1);

    // 4. Timeout global arrival order with row reuse + zero-bubble reload across 3-beat bursts.
    base_rs = rs;
    send_r(32'h0000_0900, 3'd0, 4'd0); // row 0 (completes to free row 0)
    send_r(32'h0000_0A00, 3'd1, 4'd2); // row 1 (3 beats, stalls)
    send_r(32'h0000_0B00, 3'd2, 4'd2); // row 2 (3 beats, stalls)
    repeat (3) step;
    push_r(3'd0, 32'h0000_5555, 1'b1);
    repeat (4) step;
    expect_r(base_rs + 0, 3'd0, 32'h0000_5555, 2'd0, 1'b1);
    send_r(32'h0000_0C00, 3'd3, 4'd2); // reuses row 0 (3 beats, stalls; youngest arrival)
    repeat (40) step;
    if (nl_status_timed_out !== 1'b1 || rs != base_rs + 10) begin
      $display("ASSERT_FAIL: order timeout did not drain to=%0d rs=%0d exp=%0d",
               nl_status_timed_out, rs, base_rs + 10);
      $finish(1);
    end
    // Verify strict global arrival order (ID 1, ID 2, ID 3) and zero bubble between beats!
    for (k = 0; k < 9; k = k + 1) begin
      expect_r(base_rs + 1 + k, (k < 3) ? 3'd1 : ((k < 6) ? 3'd2 : 3'd3),
               32'h0000_0000, 2'd2, ((k % 3) == 2));
      if (k > 0 && r_cyc[(base_rs + 1 + k) & 63] !== r_cyc[(base_rs + k) & 63] + 1) begin
        $display("ASSERT_FAIL: order timeout reload bubble at beat %0d: cyc=%0d prev=%0d",
                 k, r_cyc[(base_rs + 1 + k) & 63], r_cyc[(base_rs + k) & 63]);
        $finish(1);
      end
    end
    $display("CAPACITY_PASS case=outlet_edge_order cycles=%0d", cyc);
    $finish(0);
  end
endmodule
"""


def render_outlet_edge_pooled_unowned_tb(component):
    """Pooled ID continuous unowned RID must not emit completions or suppress R watchdog expiry."""
    decls, conns = [], []
    for p in component["ports"]:
        pname, w = p["name"], p["width"]
        kind = "reg" if p["input"] else "wire"
        init = " = 0" if kind == "reg" else ""
        span = f"[{w - 1}:0] " if w > 1 else ""
        decls.append(f"  {kind} {span}{pname}{init};")
        conns.append(f".{pname}({pname})")
    return f"""`timescale 1ns/1ps
module tb;
{chr(10).join(decls)}
  {component['module']} dut({", ".join(conns)});
  always #5 nl_clk = ~nl_clk;
  integer rrsp_cnt, cyc;
  reg [1:0] issued_pid;
  reg saw_ar;
  task step;
    begin
      @(posedge nl_clk); #1; cyc = cyc + 1;
      if (nl_axi_arvalid && nl_axi_arready) begin
        issued_pid = nl_axi_arid;
        saw_ar = 1'b1;
      end
      if (nl_rrsp_valid && nl_rrsp_ready) rrsp_cnt = rrsp_cnt + 1;
    end
  endtask
  initial begin
    nl_reset_n = 1'b0; nl_axi_arready = 1'b1; nl_axi_awready = 1'b1; nl_axi_wready = 1'b1;
    nl_rrsp_ready = 1'b1; nl_wrsp_ready = 1'b1;
    rrsp_cnt = 0; cyc = 0; saw_ar = 1'b0; issued_pid = 2'd0;
    repeat (4) @(posedge nl_clk); #1;
    nl_reset_n = 1'b1; step;

    nl_rreq_valid = 1'b1; nl_rreq_write = 1'b0;
    nl_rreq_address = 32'h0000_0100; nl_rreq_id = 4'd3; nl_rreq_length = 4'd0;
    nl_rreq_size = 3'd2; nl_rreq_burst = 2'd1; nl_rreq_cache = 4'b0011;
    nl_rreq_protection = 3'd0; nl_rreq_source = 1'b1; nl_rreq_count = 6'd4;
    nl_rreq_first = 1'b1; nl_rreq_last = 1'b1; nl_rreq_error = 1'b0;
    while (!nl_rreq_ready) step;
    step;
    nl_rreq_valid = 1'b0;
    while (!saw_ar) step;

    // Continuously drive an UNOWNED physical RID (issued_pid ^ 2'd1): must NEVER produce an OK
    // response before timeout AND must NOT suppress R watchdog expiry!
    nl_axi_rvalid = 1'b1; nl_axi_rid = issued_pid ^ 2'd1;
    nl_axi_rdata = 32'hBAD0_CAFE; nl_axi_rresp = 2'd0; nl_axi_rlast = 1'b1;
    repeat (12) begin
      step;
      if (!nl_status_timed_out && rrsp_cnt != 0) begin
        $display("ASSERT_FAIL: unowned pooled RID leaked rrsp before timeout!");
        $finish(1);
      end
    end
    repeat (20) step;
    nl_axi_rvalid = 1'b0;
    repeat (4) step;
    if (nl_status_timed_out !== 1'b1 || rrsp_cnt != 1) begin
      $display("ASSERT_FAIL: pooled unowned RID suppressed timeout or bad rrsp=%0d to=%0d", rrsp_cnt, nl_status_timed_out);
      $finish(1);
    end
    $display("CAPACITY_PASS case=outlet_edge_pooled_unowned cycles=%0d", cyc);
    $finish(0);
  end
endmodule
"""


def run_extended_edge(cli, fixture, work, sim, sim_config):
    """Run extended transaction scenarios: R/W=1 & non-p2 splits, direct, clock gating, outlet edges."""
    # 1. R/W=1 and non-power-of-2 splits, plus response_direct (read_interleaving_disabled).
    net_variants = [
        ("split_r1", dict(k=32, data_bits=64, src_bits=64, src_k=32, protocol="axi4",
                          split=(1, 31), id_width=None, id_policy=None, timeout=None,
                          async_cdc=False, separate=False, mode="split"), {}),
        ("split_w1", dict(k=32, data_bits=64, src_bits=64, src_k=32, protocol="axi4",
                          split=(31, 1), id_width=None, id_policy=None, timeout=None,
                          async_cdc=False, separate=False, mode="split"), {}),
        ("split_np2", dict(k=32, data_bits=64, src_bits=64, src_k=32, protocol="axi4",
                           split=(13, 19), id_width=None, id_policy=None, timeout=None,
                           async_cdc=False, separate=False, mode="split"), {}),
        ("direct_k32", dict(k=32, data_bits=64, src_bits=64, src_k=32, protocol="axi4",
                            split=None, id_width=None, id_policy=None, timeout=None,
                            async_cdc=False, separate=False, mode="standard"),
         {"read_interleaving_disabled": True}),
        ("icg_dual", dict(k=32, data_bits=64, src_bits=64, src_k=32, protocol="axi4",
                          split=None, id_width=None, id_policy=None, timeout=None,
                          async_cdc=False, separate=False, mode="standard"),
         {"clock_gating": False}),
        ("icg_single", dict(k=32, data_bits=64, src_bits=64, src_k=32, protocol="axi4",
                            split=None, id_width=None, id_policy=None, timeout=None,
                            async_cdc=False, separate=False, mode="standard"),
         {"clock_gating": True}),
        ("merge_wrap_unsplit", dict(k=32, data_bits=256, src_bits=64, src_k=32, protocol="axi4",
                                    split=None, id_width=None, id_policy=None, timeout=None,
                                    async_cdc=False, separate=False, mode="merge_unsplit"), {}),
    ]
    for label, spec, extra in net_variants:
        sub = work / label
        sub.mkdir(parents=True, exist_ok=True)
        cfg = build_config(label, spec)
        if extra.get("read_interleaving_disabled"):
            cfg["targets"][0]["read_interleaving_disabled"] = True
        if "clock_gating" in extra:
            cfg["clock_gating"] = True
            cfg["clock_domains"][0]["gated"] = True
            cfg["targets"][0]["clock_gating"] = {"single_gate": extra["clock_gating"]}
        cfg_path = sub / "input.yaml"
        cfg_path.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
        rtl_dir = sub / "rtl"
        gen = subprocess.run([str(cli), "generate", str(cfg_path), "--out-dir", str(rtl_dir)],
                             capture_output=True, text=True, timeout=180, check=False)
        assert gen.returncode == 0, f"generate {label} failed: {gen.stderr}"
        stem = f"nocloom_cap_{label}"
        mapping = json.loads((rtl_dir / f"{stem}.map.json").read_text(encoding="utf-8"))
        (sub / "network.v").write_text(sim_engine.generated_rtl(rtl_dir / f"{stem}.v"), encoding="utf-8")
        (sub / "tb.sv").write_text(render_tb(mapping, spec), encoding="utf-8")
        res = sim_engine.Simulation(sub, "network.v", engine=sim, config=sim_config,
                                    success=("CAPACITY_PASS",)).run()
        print(f"[extended_edge/{label}] rc={res.returncode}\n{res.stdout}", flush=True)
        if res.returncode != 0:
            if res.stderr:
                print(res.stderr[-2000:], file=sys.stderr, flush=True)
            return res.returncode

    # 2. Direct compact outlet fixture edge checks.
    if fixture is not None:
        edge_specs = [
            ("edge_ilv", ["--param", "capacity=32", "--param", "windowed=1", "--param", "interleave=1",
                          "--param", "id_bits=3", "--param", "data_bits=32", "--param", "packet_len_bits=4",
                          "--param", "timeout_cycles=16", "--param", "timeout_error_on_expiry=1"],
             render_outlet_edge_ilv_tb),
            ("edge_order_and_bad_rid", ["--param", "capacity=32", "--param", "windowed=1", "--param", "interleave=1",
                                        "--param", "id_bits=3", "--param", "data_bits=32", "--param", "packet_len_bits=4",
                                        "--param", "timeout_cycles=24", "--param", "timeout_error_on_expiry=1"],
             render_outlet_edge_order_tb),
            ("edge_nonilv_report", ["--param", "capacity=32", "--param", "windowed=1", "--param", "interleave=0",
                                    "--param", "id_bits=3", "--param", "data_bits=32", "--param", "packet_len_bits=4",
                                    "--param", "timeout_cycles=16", "--param", "timeout_error_on_expiry=0"],
             render_outlet_edge_nonilv_report_tb),
            ("edge_pooled_unowned", ["--param", "capacity=32", "--param", "interleave=1", "--param", "id_bits=4",
                                     "--param", "pooled_id_bits=2", "--param", "data_bits=32", "--param", "packet_len_bits=4",
                                     "--param", "timeout_cycles=16", "--param", "timeout_error_on_expiry=1"],
             render_outlet_edge_pooled_unowned_tb),
        ]
        for label, params, renderer in edge_specs:
            sub = work / label
            sub.mkdir(parents=True, exist_ok=True)
            gen = subprocess.run(
                [str(fixture.resolve()), "target_capacity_formal", str(sub), *params],
                capture_output=True, text=True, timeout=120, check=False,
            )
            assert gen.returncode == 0, f"fixture {label} failed: {gen.stderr}\n{gen.stdout}"
            component = json.loads((sub / "ports.json").read_text(encoding="utf-8"))[0]
            (sub / "tb.sv").write_text(renderer(component), encoding="utf-8")
            res = sim_engine.Simulation(sub, "network.v", engine=sim, config=sim_config,
                                        success=("CAPACITY_PASS",)).run()
            print(f"[extended_edge/{label}] rc={res.returncode}\n{res.stdout}", flush=True)
            if res.returncode != 0:
                if res.stderr:
                    print(res.stderr[-2000:], file=sys.stderr, flush=True)
                return res.returncode
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--cli", type=Path, required=True)
    ap.add_argument("--work", type=Path, required=True)
    ap.add_argument("--case", choices=sorted(CASES), required=True)
    ap.add_argument("--fixture", type=Path, default=None)
    sim_engine.add_arguments(ap)
    args = ap.parse_args()
    spec = CASES[args.case]
    t0 = time.monotonic()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=f"cap-{args.case}-", dir=args.work)).resolve()
    if args.case == "extended_edge":
        return run_extended_edge(args.cli.resolve(), args.fixture, work, args.sim, args.sim_config)
    cfg = build_config(args.case, spec)
    cfg_path = work / "input.yaml"
    cfg_path.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
    rtl_dir = work / "rtl"
    gen = subprocess.run([str(args.cli.resolve()), "generate", str(cfg_path), "--out-dir", str(rtl_dir)],
                         capture_output=True, text=True, timeout=180, check=False)
    assert gen.returncode == 0, f"generate failed: {gen.stderr}"
    stem = f"nocloom_cap_{args.case}"
    mapping = json.loads((rtl_dir / f"{stem}.map.json").read_text(encoding="utf-8"))
    assert mapping["definition"]["outstanding"]["targets"]["t0"] == spec["k"]
    if spec["split"] is not None:
        splits = mapping["definition"]["outstanding"]["target_capacity_splits"]["t0"]
        assert splits == {"reads": spec["split"][0], "writes": spec["split"][1]}, splits
    if spec["id_policy"] == "pooled":
        port = mapping["definition"]["target_ids"]["ports"]["t0"]
        encodings = 1 << spec["id_width"]
        if spec["split"] is None:
            assert port["slots_per_direction"] == min(spec["k"], encodings), port
        else:
            assert port["read_slots"] == min(spec["split"][0], encodings), port
            assert port["write_slots"] == min(spec["split"][1], encodings), port
    (work / "network.v").write_text(sim_engine.generated_rtl(rtl_dir / f"{stem}.v"), encoding="utf-8")
    (work / "tb.sv").write_text(render_tb(mapping, spec), encoding="utf-8")
    res = sim_engine.Simulation(work, "network.v", engine=args.sim, config=args.sim_config,
                                success=("CAPACITY_PASS",)).run()
    dt = round(time.monotonic() - t0, 2)
    print(f"[{args.case}] elapsed={dt}s rc={res.returncode}\n{res.stdout}", flush=True)
    if res.returncode != 0:
        if res.stderr:
            print(res.stderr[-2000:], file=sys.stderr, flush=True)
        return res.returncode
    if args.case == "local_fairness" and args.fixture is not None:
        return run_outlet_local_vs_target_fairness(args.fixture, work, args.sim, args.sim_config)
    return 0


if __name__ == "__main__":
    sys.exit(main())
