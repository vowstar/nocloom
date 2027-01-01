"""Transaction regressions for shadowed ordinary mappings and decode-miss routing.

Covers non-default completely shadowed targets across protocols, AXI5 translation targets,
multi-flow shadowing, local decode-miss completion, narrow-address high-mapping fallback,
and narrowed rejection diagnostics.
"""
import argparse
import csv
import json
from pathlib import Path
import re
import subprocess
import sys

from sim_engine import Simulation


def base_doc(name, initiators, targets, connectivity="all", extra=None):
    doc = dict(
        schema_version=10,
        name=name,
        address_width=32,
        reset_ports=[dict(name="reset_n")],
        test_ports=[dict(name="test")],
        clock_domains=[
            dict(name="main", clock_port="clk_main", reset_port="reset_n", test_port="test")
        ],
        initiators=initiators,
        targets=targets,
        connectivity=connectivity,
        output=dict(backend="verilog", language="verilog_2001"),
    )
    if extra:
        doc.update(extra)
    return doc


def axi4_i(name, dw=32, iw=2, lw=8, mo=1, aw=None, default_target=None, extra=None):
    port = dict(
        name=name, clock_domain="main", protocol="axi4", data_width=dw, id_width=iw, len_width=lw
    )
    if mo != 1:
        port["max_outstanding"] = mo
    if aw is not None:
        port["address_width"] = aw
    if default_target is not None:
        port["default_target"] = default_target
    if extra:
        port.update(extra)
    return port


def axi4_t(name, mappings, dw=32, iw=4, lw=8, aw=None, flows=1, mo=1, extra=None):
    port = dict(
        name=name,
        clock_domain="main",
        protocol="axi4",
        data_width=dw,
        id_width=iw,
        len_width=lw,
        attributes="amba",
        mappings=mappings,
    )
    if aw is not None:
        port["address_width"] = aw
    if flows != 1:
        port["flows"] = flows
    if mo != 1:
        port["max_outstanding"] = mo
    if extra:
        port.update(extra)
    return port


def cover_t1(dw=32, iw=4, aw=None, mo=1):
    return axi4_t(
        "t1",
        [
            dict(base="0x00000000", size="0x00001000"),
            dict(base="0x00001000", size="0x00001000"),
        ],
        dw=dw,
        iw=iw,
        aw=aw,
        mo=mo,
    )


def std_ops_rw_t1():
    return [
        ("w", "m0", 0x00000010, 0xCAFE0001, 0, 0, 0),
        ("r", "m0", 0x00000010, 0xCAFE0001, 0, 0, 0),
        ("w", "m0", 0x00001020, 0xBEEF0002, 0, 0, 0),
        ("r", "m0", 0x00001020, 0xBEEF0002, 0, 0, 0),
        ("r", "m0", 0x00002030, 0x00000000, 3, 0, 0),
        ("w", "m0", 0x00002050, 0xDEADBEEF, 3, 0, 0),
    ]


def build_groups():
    groups = {
        "basic": [],
        "protocols": [],
        "multiflow": [],
        "rejections": [],
        "unified": [],
    }

    def add_sim(
        group,
        cid,
        cfg,
        ops,
        counts,
        *,
        extra_check=None,
        stall_targets=None,
        expected_defaults=None,
        errlog_expect=None,
    ):
        groups[group].append(
            dict(
                id=cid,
                cfg=cfg,
                expect="pass",
                ops=ops,
                counts=counts,
                extra_check=extra_check,
                stall_targets=stall_targets or [],
                expected_defaults=expected_defaults,
                errlog_expect=errlog_expect,
            )
        )

    def add_rej(group, cid, cfg, code, field=None):
        groups[group].append(
            dict(id=cid, cfg=cfg, expect="reject", code=code, field=field)
        )

    # ---- Group: basic ----
    # Full-width non-default shadowed AXI4 target: single-slot, multi-slot auto, multi-slot named.
    add_sim(
        "basic",
        "nondef_axi4_single",
        base_doc(
            "sh_basic_01",
            [axi4_i("m0", mo=1)],
            [axi4_t("t0", [dict(base="0x00000000", size="0x00002000")]), cover_t1()],
        ),
        std_ops_rw_t1(),
        {"target:t0": (0, 0), "target:t1": (2, 2)},
    )
    add_sim(
        "basic",
        "nondef_axi4_multi_auto",
        base_doc(
            "sh_basic_02",
            [axi4_i("m0", mo=4)],
            [axi4_t("t0", [dict(base="0x00000000", size="0x00002000")]), cover_t1()],
        ),
        std_ops_rw_t1(),
        {"target:t0": (0, 0), "target:t1": (2, 2)},
    )
    add_sim(
        "basic",
        "nondef_axi4_named_live",
        base_doc(
            "sh_basic_03",
            [axi4_i("m0", mo=4, default_target="t1")],
            [axi4_t("t0", [dict(base="0x00000000", size="0x00002000")]), cover_t1()],
        ),
        std_ops_rw_t1(),
        {"target:t0": (0, 0), "target:t1": (2, 2)},
    )
    # Full-width 4 KiB target shadowed by two 2 KiB sub-pages, explicit default_target: t1.
    add_sim(
        "basic",
        "nondef_subpage_2k_named_live",
        base_doc(
            "sh_basic_04",
            [axi4_i("m0", mo=4, default_target="t1")],
            [
                axi4_t("t0", [dict(base="0x00000000", size="0x00001000")]),
                axi4_t(
                    "t1",
                    [
                        dict(base="0x00000000", size="0x00000800"),
                        dict(base="0x00000800", size="0x00000800", local_address="0x800"),
                    ],
                ),
            ],
        ),
        [
            ("w", "m0", 0x00000010, 0x12345678, 0, 0, 0),
            ("r", "m0", 0x00000010, 0x12345678, 0, 0, 0),
            ("w", "m0", 0x00000810, 0x87654321, 0, 0, 0),
            ("r", "m0", 0x00000810, 0x87654321, 0, 0, 0),
            ("r", "m0", 0x00002000, 0x00000000, 3, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t1": (2, 2)},
    )
    # 256 B sub-page target shadowed by two 128 B sub-pages.
    add_sim(
        "basic",
        "nondef_subpage_128b_single",
        base_doc(
            "sh_basic_05",
            [axi4_i("m0", mo=1)],
            [
                axi4_t("t0", [dict(base="0x00001000", size="0x00000100")]),
                axi4_t(
                    "t1",
                    [
                        dict(base="0x00001000", size="0x00000080"),
                        dict(base="0x00001080", size="0x00000080"),
                    ],
                ),
            ],
        ),
        [
            ("w", "m0", 0x00001010, 0x2468ACE0, 0, 0, 0),
            ("r", "m0", 0x00001010, 0x2468ACE0, 0, 0, 0),
            ("w", "m0", 0x00001090, 0x13579BDF, 0, 0, 0),
            ("r", "m0", 0x00001090, 0x13579BDF, 0, 0, 0),
            ("r", "m0", 0x00001100, 0x00000000, 3, 0, 0),
            ("w", "m0", 0x00001120, 0xFEEDFACE, 3, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t1": (2, 2)},
    )
    # Narrower target completely shadowed: the wide initiator never reaches a narrower window.
    for slots in (1, 2):
        add_sim(
            "basic",
            f"nondef_narrow_shadowed_{slots}",
            base_doc(
                f"sh_narrow_{slots}",
                [axi4_i("m0", dw=64, mo=slots)],
                [
                    axi4_t("t0", [dict(base="0x00000000", size="0x00002000")], dw=32, iw=5),
                    cover_t1(dw=64, iw=5),
                ],
            ),
            std_ops_rw_t1(),
            {"target:t0": (0, 0), "target:t1": (2, 2)},
        )
    # Compact row-table target (max_outstanding: 32) completely shadowed.
    add_sim(
        "basic",
        "nondef_compact_row_table",
        base_doc(
            "sh_basic_06",
            [axi4_i("m0", mo=4)],
            [
                axi4_t("t0", [dict(base="0x00000000", size="0x00002000")], iw=6, mo=32),
                cover_t1(iw=6),
            ],
        ),
        std_ops_rw_t1(),
        {"target:t0": (0, 0), "target:t1": (2, 2)},
    )
    # AXI5 translation_target: t0 ordinary mapping shadowed by t1, untranslated reaches t0.
    add_sim(
        "basic",
        "nondef_axi5_translation_target",
        base_doc(
            "sh_basic_07",
            [
                dict(
                    name="m0",
                    clock_domain="main",
                    protocol="axi5",
                    data_width=64,
                    id_width=2,
                    len_width=8,
                    translation_target="t0",
                    axi5=dict(untranslated="v3", sid_width=16, ssid_width=8, mmu_flow=True),
                )
            ],
            [
                dict(
                    name="t0",
                    clock_domain="main",
                    protocol="axi5",
                    data_width=64,
                    id_width=6,
                    len_width=8,
                    attributes="amba",
                    axi5=dict(untranslated="v3", sid_width=16, ssid_width=8, mmu_flow=True),
                    mappings=[dict(base="0x00000000", size="0x00002000")],
                ),
                dict(
                    name="t1",
                    clock_domain="main",
                    protocol="axi5",
                    data_width=64,
                    id_width=6,
                    len_width=8,
                    attributes="amba",
                    axi5=dict(untranslated="v3", sid_width=16, ssid_width=8, mmu_flow=True),
                    mappings=[
                        dict(base="0x00000000", size="0x00001000"),
                        dict(base="0x00001000", size="0x00001000"),
                    ],
                ),
            ],
        ),
        [
            ("w", "m0", 0x00000010, 0x11223344, 0, 0, 0),
            ("r", "m0", 0x00000010, 0x11223344, 0, 0, 0),
            ("w", "m0", 0x00000020, 0x55667788, 0, 1, 0),
            ("r", "m0", 0x00000020, 0x55667788, 0, 1, 0),
            ("r", "m0", 0x00002030, 0x00000000, 3, 0, 0),
        ],
        {"target:t0": (1, 1), "target:t1": (1, 1)},
    )
    # Completely shadowed non-default target with error_logging watching [t0, t1].
    add_sim(
        "basic",
        "nondef_error_logging",
        base_doc(
            "sh_basic_08",
            [
                axi4_i("m0", mo=1),
                dict(name="m_apb", clock_domain="main", protocol="apb4", data_width=32),
            ],
            [axi4_t("t0", [dict(base="0x00000000", size="0x00002000")]), cover_t1()],
            connectivity=dict(m0=["t0", "t1"], m_apb=["csr"]),
            extra=dict(
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t0", "t1"], loggers=[dict(offset="0x0")])],
                )
            ),
        ),
        std_ops_rw_t1(),
        {"target:t0": (0, 0), "target:t1": (2, 2)},
    )
    # Explicit two-switch topology with shadowed non-default target.
    add_sim(
        "basic",
        "nondef_explicit_two_switch",
        base_doc(
            "sh_basic_09",
            [axi4_i("m0", mo=2)],
            [axi4_t("t0", [dict(base="0x00000000", size="0x00002000")]), cover_t1()],
            extra=dict(
                topology=dict(
                    request=dict(
                        nodes=[
                            dict(name="r0", clock_domain="main"),
                            dict(name="r1", clock_domain="main"),
                        ],
                        links=[{"from": "r0", "to": "r1"}],
                        entries=[dict(endpoint="m0", node="r0")],
                        exits=[dict(endpoint="t0", node="r1"), dict(endpoint="t1", node="r0")],
                    ),
                    response=dict(
                        nodes=[
                            dict(name="b0", clock_domain="main"),
                            dict(name="b1", clock_domain="main"),
                        ],
                        links=[{"from": "b1", "to": "b0"}],
                        entries=[dict(endpoint="t0", node="b1"), dict(endpoint="t1", node="b0")],
                        exits=[dict(endpoint="m0", node="b0")],
                    ),
                )
            ),
        ),
        std_ops_rw_t1(),
        {"target:t0": (0, 0), "target:t1": (2, 2)},
    )
    # Pure APB4 network with completely shadowed non-default APB4 target.
    add_sim(
        "basic",
        "nondef_pure_apb4_network",
        base_doc(
            "sh_basic_10",
            [dict(name="m0", clock_domain="main", protocol="apb4", data_width=32)],
            [
                dict(
                    name="t0",
                    clock_domain="main",
                    protocol="apb4",
                    data_width=32,
                    attributes="amba",
                    mappings=[dict(base="0x00000000", size="0x00002000")],
                ),
                dict(
                    name="t1",
                    clock_domain="main",
                    protocol="apb4",
                    data_width=32,
                    attributes="amba",
                    mappings=[
                        dict(base="0x00000000", size="0x00001000"),
                        dict(base="0x00001000", size="0x00001000"),
                    ],
                ),
            ],
        ),
        [
            ("apb_w", "m0", 0x00000010, 0xA1B2C3D4, 0, 0, 0),
            ("apb_r", "m0", 0x00000010, 0xA1B2C3D4, 0, 0, 0),
            ("apb_r", "m0", 0x00004000, 0x00000000, 1, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t1": (1, 1)},
    )
    # Additional full-width AXI4 miss checks at 0x4000 (explicit max_outstanding: 1 and 4).
    add_sim(
        "basic",
        "nondef_axi4_single_high_miss",
        base_doc(
            "sh_basic_11",
            [axi4_i("m0", mo=1, extra=dict(max_outstanding=1))],
            [axi4_t("t0", [dict(base="0x00000000", size="0x00002000")]), cover_t1()],
        ),
        [
            ("w", "m0", 0x00000010, 0xCAFE0001, 0, 0, 0),
            ("r", "m0", 0x00000010, 0xCAFE0001, 0, 0, 0),
            ("r", "m0", 0x00004000, 0x00000000, 3, 0, 0),
            ("w", "m0", 0x00004000, 0xDEADBEEF, 3, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t1": (1, 1)},
    )

    # ---- Group: protocols ----
    # Shadowed APB4 / AHB-Lite / AXI4-Lite / Wishbone / TL-UL targets under single-slot auto and
    # multi-slot named default_target: t1.
    proto_targets = [
        ("apb4", dict(protocol="apb4", data_width=32, attributes="amba")),
        ("ahb_lite", dict(protocol="ahb_lite", data_width=32, attributes="amba")),
        ("axi4_lite", dict(protocol="axi4_lite", data_width=32, attributes="amba")),
        ("wishbone", dict(protocol="wishbone", data_width=32, address_unit="byte")),
        ("tl_ul", dict(protocol="tl_ul", data_width=32)),
    ]
    for pname, extra in proto_targets:
        t0_base = dict(
            name="t0",
            clock_domain="main",
            mappings=[dict(base="0x00000000", size="0x00002000")],
            **extra,
        )
        add_sim(
            "protocols",
            f"nondef_{pname}_single",
            base_doc(f"sh_p_{pname}_1", [axi4_i("m0", mo=1)], [t0_base, cover_t1()]),
            std_ops_rw_t1(),
            {"target:t0": (0, 0), "target:t1": (2, 2)},
        )
        add_sim(
            "protocols",
            f"nondef_{pname}_named_live",
            base_doc(
                f"sh_p_{pname}_4",
                [axi4_i("m0", mo=4, default_target="t1")],
                [t0_base, cover_t1()],
            ),
            [
                ("w", "m0", 0x00000010, 0x55667788, 0, 0, 0),
                ("r", "m0", 0x00000010, 0x55667788, 0, 0, 0),
                ("r", "m0", 0x00004000, 0x00000000, 3, 0, 0),
            ],
            {"target:t0": (0, 0), "target:t1": (1, 1)},
        )

    # ---- Group: multiflow ----
    # Multi-flow t0 (flow 0 shadowed, flow 1 live), m0 reaches t0.f0 + t1 (auto miss).
    add_sim(
        "multiflow",
        "mf_shadow_f0_auto_t1",
        base_doc(
            "sh_mf_01",
            [axi4_i("m0", mo=1), axi4_i("m1", mo=1)],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", flow=0),
                        dict(base="0x00010000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=5,
                ),
                cover_t1(iw=5),
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0), "t1"],
                m1=[dict(target="t0", target_path=1), "t1"],
            ),
        ),
        [
            ("w", "m0", 0x00000010, 0x11112222, 0, 0, 0),
            ("r", "m0", 0x00000010, 0x11112222, 0, 0, 0),
            ("r", "m0", 0x00002010, 0x00000000, 3, 0, 0),
            ("w", "m1", 0x00010020, 0x33334444, 0, 0, 0),
            ("r", "m1", 0x00010020, 0x33334444, 0, 0, 0),
        ],
        {"target:t0": (1, 1), "target:t1": (1, 1)},
    )
    # Multi-flow t0 (flow 0 shadowed, flow 1 live), m0 multi-slot with default_target: t1 (aw=32 and aw=28).
    for suffix, aw in [("aw32", None), ("aw28", 28)]:
        add_sim(
            "multiflow",
            f"mf_shadow_f0_def_t1_{suffix}",
            base_doc(
                f"sh_mf_def_{suffix}",
                [axi4_i("m0", mo=4, default_target="t1"), axi4_i("m1", mo=4)],
                [
                    axi4_t(
                        "t0",
                        [
                            dict(base="0x00000000", size="0x00002000", flow=0),
                            dict(base="0x00010000", size="0x00001000", flow=1),
                        ],
                        flows=2,
                        iw=6,
                        aw=aw,
                    ),
                    cover_t1(iw=6, aw=aw),
                ],
                connectivity=dict(
                    m0=[dict(target="t0", target_path=0), "t1"],
                    m1=[dict(target="t0", target_path=1), "t1"],
                ),
            ),
            [
                ("w", "m0", 0x00000010, 0x11112222, 0, 0, 0),
                ("r", "m0", 0x00000010, 0x11112222, 0, 0, 0),
                ("r", "m0", 0x00010010, 0x00000000, 3, 0, 0),
                ("w", "m1", 0x00010010, 0x33334444, 0, 0, 0),
                ("r", "m1", 0x00010010, 0x33334444, 0, 0, 0),
            ],
            {"target:t0": (1, 1), "target:t1": (1, 1)},
        )
    # Self-shadowed single multi-flow target: m0 single-slot connects only to shadowed t0.f0 (aw=32 and aw=28).
    for suffix, aw, iw in [("aw32", None, 5), ("aw28", 28, 6)]:
        add_sim(
            "multiflow",
            f"mf_self_shadow_single_{suffix}",
            base_doc(
                f"sh_mf_self_{suffix}",
                [axi4_i("m0", mo=1), axi4_i("m1", mo=1)],
                [
                    axi4_t(
                        "t0",
                        [
                            dict(base="0x00000000", size="0x00002000", flow=0),
                            dict(base="0x00000000", size="0x00001000", flow=1),
                            dict(base="0x00001000", size="0x00001000", flow=1),
                        ],
                        flows=2,
                        iw=iw,
                        aw=aw,
                    )
                ],
                connectivity=dict(
                    m0=[dict(target="t0", target_path=0)],
                    m1=[dict(target="t0", target_path=1)],
                ),
            ),
            [
                ("r", "m0", 0x00000010, 0x00000000, 3, 0, 0),
                ("w", "m0", 0x00001010, 0xDEAD0001, 3, 0, 0),
                ("r", "m0", 0x00002010, 0x00000000, 3, 0, 0),
                ("w", "m1", 0x00000020, 0x13572468, 0, 0, 0),
                ("r", "m1", 0x00000020, 0x13572468, 0, 0, 0),
            ],
            {"target:t0": (1, 1)},
        )
    # Two multi-flow targets with flow 0 shadowed by flow 1, m0 single-slot connects only to flow 0.
    add_sim(
        "multiflow",
        "mf_two_targets_shadow_single",
        base_doc(
            "sh_mf_two_1",
            [axi4_i("m0", mo=1), axi4_i("m1", mo=1)],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", flow=0),
                        dict(base="0x00010000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=6,
                    aw=28,
                ),
                axi4_t(
                    "t1",
                    [
                        dict(base="0x00002000", size="0x00002000", flow=0),
                        dict(base="0x00000000", size="0x00001000", flow=1),
                        dict(base="0x00001000", size="0x00001000", flow=1),
                        dict(base="0x00002000", size="0x00001000", flow=1),
                        dict(base="0x00003000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=6,
                    aw=28,
                ),
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0), dict(target="t1", target_path=0)],
                m1=[dict(target="t0", target_path=1), dict(target="t1", target_path=1)],
            ),
        ),
        [
            ("r", "m0", 0x00000010, 0x00000000, 3, 0, 0),
            ("w", "m0", 0x00002010, 0x99998888, 3, 0, 0),
            ("w", "m1", 0x00000010, 0xABCD0001, 0, 0, 0),
            ("r", "m1", 0x00000010, 0xABCD0001, 0, 0, 0),
            ("w", "m1", 0x00010010, 0xABCD0002, 0, 0, 0),
            ("r", "m1", 0x00010010, 0xABCD0002, 0, 0, 0),
        ],
        {"target:t0": (1, 1), "target:t1": (1, 1)},
    )
    # Multi-flow t0 (small flow 0 shadowed, large flow 1 live), m0 reaches both with default_target: t0.
    for suffix, f1_size, aw, iw in [
        ("64k_aw32", "0x00010000", None, 5),
        ("16k_aw28", "0x00004000", 28, 6),
    ]:
        add_sim(
            "multiflow",
            f"mf_both_flows_def_t0_{suffix}",
            base_doc(
                f"sh_mf_both_{suffix}",
                [axi4_i("m0", mo=4, default_target="t0")],
                [
                    axi4_t(
                        "t0",
                        [
                            dict(base="0x00000000", size="0x00002000", flow=0),
                            dict(base="0x00010000", size=f1_size, flow=1),
                        ],
                        flows=2,
                        iw=iw,
                        aw=aw,
                    ),
                    cover_t1(iw=iw, aw=aw),
                ],
            ),
            [
                ("w", "m0", 0x00000010, 0xAAAABBBB, 0, 0, 0),
                ("r", "m0", 0x00000010, 0xAAAABBBB, 0, 0, 0),
                ("w", "m0", 0x00010010, 0x55556666, 0, 0, 0),
                ("r", "m0", 0x00010010, 0x55556666, 0, 0, 0),
                ("r", "m0", 0x00030000, 0x00000000, 3, 0, 0),
            ],
            {"target:t0": (1, 1), "target:t1": (1, 1)},
        )
    # Multi-flow implicit miss skips smaller shadowed t0.f0 (8 KiB) and picks live t1.f0 (64 KiB).
    add_sim(
        "multiflow",
        "mf_implicit_miss_skips_shadow",
        base_doc(
            "sh_mf_imp",
            [axi4_i("m0", mo=4), axi4_i("m1", mo=4)],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", flow=0),
                        dict(base="0x00020000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=6,
                    aw=28,
                ),
                axi4_t(
                    "t1",
                    [
                        dict(base="0x00010000", size="0x00010000", flow=0),
                        dict(base="0x00000000", size="0x00001000", flow=1),
                        dict(base="0x00001000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=6,
                    aw=28,
                ),
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0), dict(target="t1", target_path=0)],
                m1=[dict(target="t0", target_path=1), dict(target="t1", target_path=1)],
            ),
        ),
        [
            ("w", "m0", 0x00010010, 0x77778888, 0, 0, 0),
            ("r", "m0", 0x00010010, 0x77778888, 0, 0, 0),
            ("r", "m0", 0x00040000, 0x00000000, 3, 0, 0),
            ("w", "m1", 0x00020010, 0x9999AAAA, 0, 0, 0),
            ("r", "m1", 0x00020010, 0x9999AAAA, 0, 0, 0),
        ],
        {"target:t0": (1, 1), "target:t1": (1, 1)},
    )
    # Shadowed low mapping + live high mapping above 16-bit initiator, named default_target: t0 (32-bit and 64-bit).
    add_sim(
        "multiflow",
        "low_shadow_high_live_def_t0_32b",
        base_doc(
            "sh_lohi_32",
            [axi4_i("m0", mo=4, aw=16, default_target="t0"), axi4_i("m1", mo=4, aw=32)],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000"),
                        dict(base="0x00010000", size="0x00001000"),
                    ],
                    iw=6,
                ),
                cover_t1(iw=6),
            ],
        ),
        [
            ("w", "m0", 0x00000010, 0x10203040, 0, 0, 0),
            ("r", "m0", 0x00000010, 0x10203040, 0, 0, 0),
            ("r", "m0", 0x00003010, 0x00000000, 3, 0, 0),
            ("w", "m1", 0x00010020, 0x50607080, 0, 0, 0),
            ("r", "m1", 0x00010020, 0x50607080, 0, 0, 0),
        ],
        {"target:t0": (1, 1), "target:t1": (1, 1)},
    )
    add_sim(
        "multiflow",
        "low_shadow_high_live_def_t0_64b",
        base_doc(
            "sh_lohi_64",
            [
                axi4_i("cpu0", dw=64, iw=4, mo=4, aw=16, default_target="t0"),
                axi4_i("cpu1", dw=64, iw=4, mo=4, aw=32, extra=dict(access="write_only")),
            ],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000"),
                        dict(base="0x00010000", size="0x00001000"),
                    ],
                    dw=64,
                    iw=6,
                    aw=32,
                ),
                cover_t1(dw=64, iw=6, aw=32),
            ],
        ),
        [
            ("w", "cpu0", 0x00000010, 0x05060708, 0, 0, 0),
            ("r", "cpu0", 0x00000010, 0x05060708, 0, 0, 0),
            ("r", "cpu0", 0x00008000, 0x00000000, 3, 0, 0),
            ("w", "cpu1", 0x00010010, 0xAABBCCDD, 0, 0, 0),
        ],
        {"target:t0": (0, 1), "target:t1": (1, 1)},
    )
    # Narrow 16-bit initiator WITHOUT default_target reaching only shadowed low mapping of a flow
    # that has a live high mapping at 0x10000: both multi-slot and single-slot must return DECERR.
    for suffix, mo in [("multi", 4), ("single", 1)]:
        add_sim(
            "multiflow",
            f"narrow_aw_high_live_no_def_{suffix}",
            base_doc(
                f"sh_narrow_{suffix}",
                [
                    axi4_i("m0", mo=mo, aw=16),
                    axi4_i("m1", mo=mo, aw=32),
                    axi4_i("m2", mo=mo, aw=32),
                ],
                [
                    axi4_t(
                        "t0",
                        [
                            dict(base="0x00000000", size="0x00002000", flow=0),
                            dict(base="0x00010000", size="0x00001000", flow=0),
                            dict(base="0x00000000", size="0x00001000", flow=1),
                            dict(base="0x00001000", size="0x00001000", flow=1),
                        ],
                        flows=2,
                        iw=6,
                        aw=32,
                    )
                ],
                connectivity=dict(
                    m0=[dict(target="t0", target_path=0)],
                    m1=[dict(target="t0", target_path=1)],
                    m2=[dict(target="t0", target_path=0)],
                ),
            ),
            [
                ("r", "m0", 0x00003000, 0x00000000, 3, 0, 0),
                ("w", "m0", 0x00000010, 0xDEADBEEF, 3, 0, 0),
                ("r", "m0", 0x00000010, 0x00000000, 3, 0, 0),
                ("w", "m2", 0x00010010, 0x12345678, 0, 0, 0),
                ("r", "m2", 0x00010010, 0x12345678, 0, 0, 0),
                ("w", "m1", 0x00000010, 0x87654321, 0, 0, 0),
                ("r", "m1", 0x00000010, 0x87654321, 0, 0, 0),
            ],
            {"target:t0": (2, 2)},
        )
    # Conditional mappings: t0 shadowed under boot=false, live under boot=true.
    add_sim(
        "multiflow",
        "conditional_one_mode_live",
        base_doc(
            "sh_cond_live",
            [axi4_i("m0", mo=1)],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", when=dict(boot=False)),
                        dict(base="0x00000000", size="0x00002000", when=dict(boot=True)),
                    ],
                ),
                axi4_t(
                    "t1",
                    [
                        dict(base="0x00000000", size="0x00001000", when=dict(boot=False)),
                        dict(base="0x00001000", size="0x00001000", when=dict(boot=False)),
                    ],
                ),
            ],
            extra=dict(
                address_inputs=[dict(name="boot_pin", width=1, clock_domain="main")],
                address_selectors=[dict(name="boot", equals=dict(boot_pin=1))],
            ),
        ),
        [
            ("pin", "boot_pin", 0, 0, 0, 0, 0),
            ("w", "m0", 0x00000010, 0x11110001, 0, 0, 0),
            ("r", "m0", 0x00000010, 0x11110001, 0, 0, 0),
            ("r", "m0", 0x00002010, 0x00000000, 3, 0, 0),
            ("pin", "boot_pin", 1, 0, 0, 0, 0),
            ("w", "m0", 0x00000020, 0x22220002, 0, 0, 0),
            ("r", "m0", 0x00000020, 0x22220002, 0, 0, 0),
        ],
        {"target:t0": (1, 1), "target:t1": (1, 1)},
    )
    # Two route classes on initiator with multi-flow target (rc0->f0 shadowed, rc1->f1 live), default_target: t0.
    add_sim(
        "multiflow",
        "route_classes_mf_def_t0",
        base_doc(
            "sh_rc_deft0",
            [
                axi4_i(
                    "m0",
                    mo=4,
                    default_target="t0",
                    extra=dict(
                        route_classes=["rc0", "rc1"],
                        default_class="rc1",
                        id_ranges=[dict(first=0, last=1, **{"class": "rc0"})],
                    ),
                )
            ],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", flow=0),
                        dict(base="0x00010000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=6,
                ),
                cover_t1(iw=6),
            ],
            connectivity=dict(
                m0=[
                    dict(source_path=0, target="t0", target_path=0),
                    dict(source_path=0, target="t1"),
                    dict(source_path=1, target="t0", target_path=1),
                    dict(source_path=1, target="t1"),
                ]
            ),
        ),
        [
            ("w", "m0", 0x00000010, 0xAA000001, 0, 0, 0),
            ("r", "m0", 0x00000010, 0xAA000001, 0, 0, 0),
            ("r", "m0", 0x00002030, 0x00000000, 3, 0, 0),
            ("w", "m0", 0x00010020, 0xBB000002, 0, 0, 2),
            ("r", "m0", 0x00010020, 0xBB000002, 0, 0, 2),
            ("r", "m0", 0x00002030, 0x00000000, 3, 0, 2),
        ],
        {"target:t0": (1, 1), "target:t1": (1, 1)},
    )
    # Parity-only error log does not force a target miss path for single-slot shadowed-only source.
    add_sim(
        "multiflow",
        "mf_self_shadow_parity_log_local",
        base_doc(
            "sh_mf_parity",
            [
                axi4_i("m0", mo=1),
                axi4_i("m1", mo=1),
                dict(name="m_apb", clock_domain="main", protocol="apb4", data_width=32),
            ],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", flow=0),
                        dict(base="0x00000000", size="0x00001000", flow=1),
                        dict(base="0x00001000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=5,
                )
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0)],
                m1=[dict(target="t0", target_path=1)],
                m_apb=["csr"],
            ),
            extra=dict(
                clock_domains=[
                    dict(
                        name="main",
                        clock_port="clk_main",
                        reset_port="reset_n",
                        test_port="test",
                        parity_error_port="parity_err",
                    )
                ],
                transport=dict(link_parity=dict(header=True, payload=True)),
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="plog", watch_parity=True, loggers=[dict(offset="0x0")])],
                ),
            ),
        ),
        [
            ("r", "m0", 0x00000010, 0x00000000, 3, 0, 0),
            ("w", "m1", 0x00000020, 0x42424242, 0, 0, 0),
            ("r", "m1", 0x00000020, 0x42424242, 0, 0, 0),
        ],
        {"target:t0": (1, 1)},
    )

    # ---- Group: rejections ----
    # Named default target completely shadowed (single-slot and multi-slot).
    add_rej(
        "rejections",
        "rej_shadow_default_single",
        base_doc(
            "sh_rej_01",
            [axi4_i("m0", mo=1, default_target="t0")],
            [axi4_t("t0", [dict(base="0x00000000", size="0x00002000")]), cover_t1()],
        ),
        "NCL_CONNECTIVITY_REFERENCE",
        "initiators[0].default_target",
    )
    add_rej(
        "rejections",
        "rej_shadow_default_multi",
        base_doc(
            "sh_rej_02",
            [axi4_i("m0", mo=4, default_target="t0")],
            [axi4_t("t0", [dict(base="0x00000000", size="0x00002000")]), cover_t1()],
        ),
        "NCL_CONNECTIVITY_REFERENCE",
        "initiators[0].default_target",
    )
    # Multi-flow named default target reaching only shadowed flow 0 (single and multi-slot).
    add_rej(
        "rejections",
        "rej_mf_default_shadow_flow_single",
        base_doc(
            "sh_rej_03",
            [axi4_i("m0", mo=1, default_target="t0"), axi4_i("m1", mo=1)],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", flow=0),
                        dict(base="0x00010000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=5,
                ),
                cover_t1(iw=5),
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0), "t1"],
                m1=[dict(target="t0", target_path=1), "t1"],
            ),
        ),
        "NCL_CONNECTIVITY_REFERENCE",
        "initiators[0].default_target",
    )
    add_rej(
        "rejections",
        "rej_mf_default_shadow_flow_multi",
        base_doc(
            "sh_rej_04",
            [axi4_i("m0", mo=4, default_target="t0"), axi4_i("m1", mo=4)],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", flow=0),
                        dict(base="0x00010000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=6,
                    aw=28,
                ),
                cover_t1(iw=6, aw=28),
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0), "t1"],
                m1=[dict(target="t0", target_path=1), "t1"],
            ),
        ),
        "NCL_CONNECTIVITY_REFERENCE",
        "initiators[0].default_target",
    )
    # Routed-miss multi-slot initiator reaching only shadowed flows (single and two multi-flow targets).
    add_rej(
        "rejections",
        "rej_mf_self_shadow_multi",
        base_doc(
            "sh_rej_05",
            [axi4_i("m0", mo=4), axi4_i("m1", mo=1)],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", flow=0),
                        dict(base="0x00000000", size="0x00001000", flow=1),
                        dict(base="0x00001000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=5,
                )
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0)],
                m1=[dict(target="t0", target_path=1)],
            ),
        ),
        "NCL_CONNECTIVITY_REFERENCE",
        "connectivity",
    )
    add_rej(
        "rejections",
        "rej_mf_two_targets_shadow_multi",
        base_doc(
            "sh_rej_06",
            [axi4_i("m0", mo=4), axi4_i("m1", mo=4)],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", flow=0),
                        dict(base="0x00010000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=6,
                    aw=28,
                ),
                axi4_t(
                    "t1",
                    [
                        dict(base="0x00002000", size="0x00002000", flow=0),
                        dict(base="0x00000000", size="0x00001000", flow=1),
                        dict(base="0x00001000", size="0x00001000", flow=1),
                        dict(base="0x00002000", size="0x00001000", flow=1),
                        dict(base="0x00003000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=6,
                    aw=28,
                ),
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0), dict(target="t1", target_path=0)],
                m1=[dict(target="t0", target_path=1), dict(target="t1", target_path=1)],
            ),
        ),
        "NCL_CONNECTIVITY_REFERENCE",
        "connectivity",
    )
    # Routed-miss triggers on single-slot shadowed-only initiator: shaper, selectors, error log, TL-UH.
    add_rej(
        "rejections",
        "rej_mf_shadow_shaper",
        base_doc(
            "sh_rej_07",
            [
                axi4_i(
                    "m0",
                    mo=1,
                    extra=dict(
                        qos=dict(shaper=dict(bytes_per_1024_cycles=64, burst_bytes=64))
                    ),
                ),
                axi4_i("m1", mo=1),
            ],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", flow=0),
                        dict(base="0x00000000", size="0x00001000", flow=1),
                        dict(base="0x00001000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=5,
                )
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0)],
                m1=[dict(target="t0", target_path=1)],
            ),
        ),
        "NCL_CONNECTIVITY_REFERENCE",
        "connectivity",
    )
    add_rej(
        "rejections",
        "rej_mf_shadow_selectors",
        base_doc(
            "sh_rej_08",
            [axi4_i("m0", mo=1), axi4_i("m1", mo=1)],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", flow=0),
                        dict(base="0x00000000", size="0x00001000", flow=1),
                        dict(base="0x00001000", size="0x00001000", flow=1),
                        dict(base="0x00010000", size="0x00001000", flow=1, when=dict(boot=True)),
                    ],
                    flows=2,
                    iw=5,
                )
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0)],
                m1=[dict(target="t0", target_path=1)],
            ),
            extra=dict(
                address_inputs=[dict(name="boot_pin", width=1, clock_domain="main")],
                address_selectors=[dict(name="boot", equals=dict(boot_pin=1))],
            ),
        ),
        "NCL_CONNECTIVITY_REFERENCE",
        "connectivity",
    )
    add_rej(
        "rejections",
        "rej_mf_shadow_errlog",
        base_doc(
            "sh_rej_09",
            [
                axi4_i("m0", mo=1),
                axi4_i("m1", mo=1),
                dict(name="m_apb", clock_domain="main", protocol="apb4", data_width=32),
            ],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", flow=0),
                        dict(base="0x00000000", size="0x00001000", flow=1),
                        dict(base="0x00001000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=5,
                )
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0)],
                m1=[dict(target="t0", target_path=1)],
                m_apb=["csr"],
            ),
            extra=dict(
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t0"], loggers=[dict(offset="0x0")])],
                )
            ),
        ),
        "NCL_CONNECTIVITY_REFERENCE",
        "connectivity",
    )
    add_rej(
        "rejections",
        "rej_mf_shadow_tl_uh",
        base_doc(
            "sh_rej_10",
            [
                dict(
                    name="m0",
                    clock_domain="main",
                    protocol="tl_uh",
                    data_width=32,
                    max_outstanding=1,
                ),
                axi4_i("m1", mo=1),
            ],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", flow=0),
                        dict(base="0x00000000", size="0x00001000", flow=1),
                        dict(base="0x00001000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=5,
                )
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0)],
                m1=[dict(target="t0", target_path=1)],
            ),
        ),
        "NCL_CONNECTIVITY_REFERENCE",
        "connectivity",
    )
    # Outlet/composition rejections retained without crashing: narrowed address_width and all-modes
    # shadowed conditional target.
    add_rej(
        "rejections",
        "rej_narrow_aw28_shadowed",
        base_doc(
            "sh_rej_11",
            [axi4_i("m0", mo=1)],
            [
                axi4_t("t0", [dict(base="0x00000000", size="0x00002000")], aw=28),
                cover_t1(aw=28),
            ],
        ),
        "NCL_EXCHANGE_COMPOSE",
    )
    add_rej(
        "rejections",
        "rej_cond_all_modes_shadowed",
        base_doc(
            "sh_rej_12",
            [axi4_i("m0", mo=1)],
            [
                axi4_t("t0", [dict(base="0x00000000", size="0x00002000", when=dict(boot=False))]),
                axi4_t(
                    "t1",
                    [
                        dict(base="0x00000000", size="0x00001000", when=dict(boot=False)),
                        dict(base="0x00001000", size="0x00001000", when=dict(boot=False)),
                    ],
                ),
            ],
            extra=dict(
                address_inputs=[dict(name="boot_pin", width=1, clock_domain="main")],
                address_selectors=[dict(name="boot", equals=dict(boot_pin=1))],
            ),
        ),
        "NCL_EXCHANGE_COMPOSE",
    )

    # ---- Group: unified (unified miss & default-target planning, error-log steering, address table) ----
    def lite_i(name, aw=None, default_target=None):
        p = dict(name=name, clock_domain="main", protocol="axi4_lite", data_width=32)
        if aw is not None:
            p["address_width"] = aw
        if default_target is not None:
            p["default_target"] = default_target
        return p

    def apb4_i(name, aw=None, default_target=None):
        p = dict(name=name, clock_domain="main", protocol="apb4", data_width=32)
        if aw is not None:
            p["address_width"] = aw
        if default_target is not None:
            p["default_target"] = default_target
        return p

    def lite_stripe_def_cfg(name, on_expiry):
        return base_doc(
            name,
            [
                lite_i("m0", aw=16, default_target="t1"),
                lite_i("m1"),
                apb4_i("m_obs"),
                apb4_i("m_apb"),
            ],
            [
                axi4_t(
                    "t0",
                    [],
                    iw=4,
                    mo=2,
                    extra=dict(timeout=dict(cycles=16, on_expiry=on_expiry)),
                ),
                axi4_t(
                    "t1",
                    [dict(base="0x00010000", size="0x00001000", local_address="0x00002000")],
                    iw=4,
                    mo=2,
                ),
                dict(
                    name="t_obs",
                    clock_domain="main",
                    protocol="apb4",
                    data_width=32,
                    attributes="amba",
                    mappings=[dict(base="0x00020000", size="0x00001000")],
                ),
            ],
            connectivity=dict(m0=["t0", "t1"], m1=["t0", "t1"], m_obs=["t_obs"], m_apb=["csr"]),
            extra=dict(
                address_stripes=[
                    dict(
                        name="s0",
                        base="0x00000000",
                        size="0x00002000",
                        stripe_bytes=256,
                        members=[dict(target="t0"), dict(target="t1")],
                    )
                ],
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t_obs"], loggers=[dict(offset="0x0")])],
                ),
            ),
        )

    # Narrow axi4_lite named default on stripe with high ordinary mapping and error logging.
    add_sim(
        "unified",
        "u_lite_stripe_def_expiry_err",
        lite_stripe_def_cfg("sh_u_lsde", "error"),
        [
            ("stall_r", "m1", 0x00000000, 48, 0, 0, 0),
            ("r", "m0", 0x00005014, 0x00000000, 3, 0, 0),
        ],
        {"target:t0": (1, 0), "target:t1": (0, 0)},
        stall_targets=["t0"],
        expected_defaults={"m0": "t1", "m1": "t1"},
    )
    add_sim(
        "unified",
        "u_lite_stripe_def_expiry_rep",
        lite_stripe_def_cfg("sh_u_lsdr", "report"),
        [
            ("stall_r", "m1", 0x00000000, 48, 0, 0, 0),
            ("r", "m0", 0x00005014, 0x00000000, 3, 0, 0),
        ],
        {"target:t0": (1, 0), "target:t1": (0, 0)},
        stall_targets=["t0"],
        expected_defaults={"m0": "t1", "m1": "t1"},
    )
    add_sim(
        "unified",
        "u_lite_stripe_def_write_miss",
        lite_stripe_def_cfg("sh_u_lsdw", "report"),
        [
            ("stall_r", "m1", 0x00000000, 48, 0, 0, 0),
            ("w", "m0", 0x00005014, 0xDEADBEEF, 3, 0, 0),
        ],
        {"target:t0": (1, 0), "target:t1": (0, 0)},
        stall_targets=["t0"],
        expected_defaults={"m0": "t1", "m1": "t1"},
    )
    # AXI4 multi-outstanding narrow source with named default on stripe and expired neighbor.
    add_sim(
        "unified",
        "u_axi4_stripe_def_expiry_rep",
        base_doc(
            "sh_u_asdr",
            [
                axi4_i("m0", mo=4, aw=16, default_target="t1"),
                axi4_i("m1", mo=1),
                axi4_i("m_obs", mo=1),
                apb4_i("m_apb"),
            ],
            [
                axi4_t(
                    "t0",
                    [],
                    iw=4,
                    mo=2,
                    extra=dict(timeout=dict(cycles=16, on_expiry="report")),
                ),
                axi4_t(
                    "t1",
                    [dict(base="0x00010000", size="0x00001000", local_address="0x00002000")],
                    iw=4,
                    mo=2,
                ),
                axi4_t("t_obs", [dict(base="0x00020000", size="0x00001000")], iw=4, mo=2),
            ],
            connectivity=dict(m0=["t0", "t1"], m1=["t0", "t1"], m_obs=["t_obs"], m_apb=["csr"]),
            extra=dict(
                address_stripes=[
                    dict(
                        name="s0",
                        base="0x00000000",
                        size="0x00002000",
                        stripe_bytes=256,
                        members=[dict(target="t0"), dict(target="t1")],
                    )
                ],
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t_obs"], loggers=[dict(offset="0x0")])],
                ),
            ),
        ),
        [
            ("stall_r", "m1", 0x00000000, 48, 0, 0, 0),
            ("r", "m0", 0x00005014, 0x00000000, 3, 0, 0),
        ],
        {"target:t0": (1, 0), "target:t1": (0, 0)},
        stall_targets=["t0"],
        expected_defaults={"m0": "t1", "m1": "t1"},
    )

    # Non-striped narrow APB4 auto default with high-address fallback and error logging.
    def apb_high_fallback_cfg(name, t0_hi, t1_hi):
        return base_doc(
            name,
            [
                apb4_i("m0", aw=16),
                axi4_i("m1", mo=2),
                axi4_i("m2", mo=2),
                axi4_i("m_obs", mo=1),
                apb4_i("m_apb"),
            ],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", flow=0),
                        dict(base=t0_hi, size="0x00001000", flow=0),
                        dict(base="0x00000000", size="0x00001000", flow=1),
                        dict(base="0x00001000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=6,
                ),
                axi4_t(
                    "t1",
                    [
                        dict(base="0x00004000", size="0x00004000", flow=0),
                        dict(base=t1_hi, size="0x00002000", flow=0),
                        dict(base="0x00004000", size="0x00002000", flow=1),
                        dict(base="0x00006000", size="0x00002000", flow=1),
                    ],
                    flows=2,
                    iw=6,
                    extra=dict(timeout=dict(cycles=16, on_expiry="report")),
                ),
                axi4_t("t_obs", [dict(base="0x00030000", size="0x00001000")], iw=6),
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0), dict(target="t1", target_path=0)],
                m1=[dict(target="t0", target_path=1), dict(target="t1", target_path=1)],
                m2=[dict(target="t0", target_path=0), dict(target="t1", target_path=0)],
                m_obs=["t_obs"],
                m_apb=["csr"],
            ),
            extra=dict(
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t_obs"], loggers=[dict(offset="0x0")])],
                )
            ),
        )

    add_sim(
        "unified",
        "u_apb_auto_high_fallback_a",
        apb_high_fallback_cfg("sh_u_ahfa", "0x00020000", "0x00010000"),
        [
            ("stall_r", "m2", 0x00010010, 48, 0, 0, 0),
            ("w", "m2", 0x00020010, 0x11223344, 0, 0, 1),
            ("r", "m2", 0x00020010, 0x11223344, 0, 0, 1),
            ("apb_r", "m0", 0x00003456, 0x00000000, 1, 0, 0),
        ],
        {"target:t0": (1, 1), "target:t1": (1, 0)},
        stall_targets=["t1"],
        expected_defaults={"m0": "t0", "m2": "t0"},
    )
    add_sim(
        "unified",
        "u_apb_auto_high_fallback_b",
        apb_high_fallback_cfg("sh_u_ahfb", "0x00010000", "0x00020000"),
        [
            ("stall_r", "m2", 0x00020010, 48, 0, 0, 0),
            ("w", "m2", 0x00010010, 0x22334455, 0, 0, 1),
            ("r", "m2", 0x00010010, 0x22334455, 0, 0, 1),
            ("apb_r", "m0", 0x00003456, 0x00000000, 1, 0, 0),
        ],
        {"target:t0": (1, 1), "target:t1": (1, 0)},
        stall_targets=["t1"],
        expected_defaults={"m0": "t0", "m2": "t0"},
    )
    # Striped network: narrow APB4 with named default_target at high address and expired t1.
    add_sim(
        "unified",
        "u_apb_stripe_named_def_hi",
        base_doc(
            "sh_u_asnh",
            [
                apb4_i("m0", aw=16, default_target="t0"),
                axi4_i("m2", mo=2),
                axi4_i("m_obs", mo=1),
                apb4_i("m_apb"),
            ],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000"),
                        dict(base="0x00010000", size="0x00001000"),
                    ],
                    iw=6,
                ),
                axi4_t(
                    "t1",
                    [
                        dict(base="0x00000000", size="0x00001000"),
                        dict(base="0x00001000", size="0x00001000"),
                    ],
                    iw=6,
                    extra=dict(timeout=dict(cycles=16, on_expiry="report")),
                ),
                axi4_t("t2", [], iw=6),
                axi4_t("t3", [], iw=6),
                axi4_t("t_obs", [dict(base="0x00030000", size="0x00001000")], iw=6),
            ],
            connectivity=dict(
                m0=["t0", "t1"], m2=["t0", "t1", "t2", "t3"], m_obs=["t_obs"], m_apb=["csr"]
            ),
            extra=dict(
                address_stripes=[
                    dict(
                        name="s0",
                        base="0x00004000",
                        size="0x00001000",
                        stripe_bytes=256,
                        members=[dict(target="t2"), dict(target="t3")],
                    )
                ],
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t_obs"], loggers=[dict(offset="0x0")])],
                ),
            ),
        ),
        [
            ("stall_r", "m2", 0x00000010, 48, 0, 0, 0),
            ("w", "m2", 0x00010010, 0xAABBCCDD, 0, 0, 1),
            ("r", "m2", 0x00010010, 0xAABBCCDD, 0, 0, 1),
            ("apb_r", "m0", 0x00003456, 0x00000000, 1, 0, 0),
        ],
        {"target:t0": (1, 1), "target:t1": (1, 0)},
        stall_targets=["t1"],
        expected_defaults={"m0": "t0", "m2": "t1"},
    )
    # Non-striped 32-bit APB4 with named default_target and error logging.
    add_sim(
        "unified",
        "u_apb_nostripe_named_def",
        base_doc(
            "sh_u_annd",
            [
                apb4_i("m0", default_target="t0"),
                axi4_i("m2", mo=2),
                axi4_i("m_obs", mo=1),
                apb4_i("m_apb"),
            ],
            [
                axi4_t("t0", [dict(base="0x00010000", size="0x00010000")], iw=6),
                axi4_t(
                    "t1",
                    [dict(base="0x00000000", size="0x00001000")],
                    iw=6,
                    extra=dict(timeout=dict(cycles=16, on_expiry="report")),
                ),
                axi4_t("t_obs", [dict(base="0x00030000", size="0x00001000")], iw=6),
            ],
            connectivity=dict(m0=["t0", "t1"], m2=["t0", "t1"], m_obs=["t_obs"], m_apb=["csr"]),
            extra=dict(
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t_obs"], loggers=[dict(offset="0x0")])],
                )
            ),
        ),
        [
            ("stall_r", "m2", 0x00000010, 48, 0, 0, 0),
            ("w", "m2", 0x00010010, 0x33445566, 0, 0, 1),
            ("r", "m2", 0x00010010, 0x33445566, 0, 0, 1),
            ("apb_r", "m0", 0x00003456, 0x00000000, 1, 0, 0),
        ],
        {"target:t0": (1, 1), "target:t1": (1, 0)},
        stall_targets=["t1"],
        expected_defaults={"m0": "t0", "m2": "t1"},
    )

    # Address-table default_target vs RTL hardware error-log target assertions.
    add_sim(
        "unified",
        "u_errlog_shadow_beats_live",
        base_doc(
            "sh_u_esbl",
            [axi4_i("m0", mo=4), axi4_i("m1", mo=1), apb4_i("m_apb")],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00001000", flow=0),
                        dict(base="0x00000000", size="0x00000800", flow=1),
                        dict(base="0x00000800", size="0x00000800", flow=1),
                    ],
                    iw=4,
                    flows=2,
                    mo=2,
                ),
                axi4_t("t1", [dict(base="0x00004000", size="0x00004000")], iw=4, mo=2),
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0), "t1"],
                m1=[dict(target="t0", target_path=1)],
                m_apb=["csr"],
            ),
            extra=dict(
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t1"], loggers=[dict(offset="0x0")])],
                )
            ),
        ),
        [
            ("r", "m0", 0x00009014, 0x00000000, 3, 0, 0),
            ("errlog_check", "m_apb", 0x00040000, 1, 0, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t1": (0, 0)},
        expected_defaults={"m0": "t1", "m1": "t0"},
        errlog_expect=dict(source="m0", target="t1", err_class=1, addr=0x00001014),
    )
    add_sim(
        "unified",
        "u_errlog_shadow_vs_stripe",
        base_doc(
            "sh_u_esvs",
            [axi4_i("m0", mo=4), axi4_i("m1", mo=1), apb4_i("m_apb")],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00001000", flow=0),
                        dict(base="0x00000000", size="0x00000800", flow=1),
                        dict(base="0x00000800", size="0x00000800", flow=1),
                    ],
                    iw=4,
                    flows=2,
                    mo=2,
                ),
                axi4_t("ddr0", [], iw=4, mo=2),
                axi4_t("ddr1", [], iw=4, mo=2),
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0), "ddr0", "ddr1"],
                m1=[dict(target="t0", target_path=1)],
                m_apb=["csr"],
            ),
            extra=dict(
                address_stripes=[
                    dict(
                        name="dram",
                        base="0x00010000",
                        size="0x00002000",
                        stripe_bytes=256,
                        members=[dict(target="ddr0"), dict(target="ddr1")],
                    )
                ],
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["ddr0", "ddr1"], loggers=[dict(offset="0x0")])],
                ),
            ),
        ),
        [
            ("r", "m0", 0x00009014, 0x00000000, 3, 0, 0),
            ("errlog_check", "m_apb", 0x00040000, 1, 0, 0, 0),
        ],
        {"target:t0": (0, 0), "target:ddr0": (0, 0), "target:ddr1": (0, 0)},
        expected_defaults={"m0": "ddr0", "m1": "t0"},
        errlog_expect=dict(source="m0", target="ddr0", err_class=1, addr=0x00000014),
    )
    add_sim(
        "unified",
        "u_errlog_narrow_inrange_live",
        base_doc(
            "sh_u_enil",
            [axi4_i("m0", mo=4, aw=16), axi4_i("m1", mo=1), axi4_i("m2", mo=1), apb4_i("m_apb")],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00001000", flow=0),
                        dict(
                            base="0x00010000",
                            size="0x00001000",
                            flow=0,
                            local_address="0x00002000",
                        ),
                        dict(base="0x00000000", size="0x00000800", flow=1),
                        dict(base="0x00000800", size="0x00000800", flow=1),
                    ],
                    iw=4,
                    flows=2,
                    mo=2,
                ),
                axi4_t("t2", [dict(base="0x00004000", size="0x00004000")], iw=4, mo=2),
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0), "t2"],
                m1=[dict(target="t0", target_path=1)],
                m2=[dict(target="t0", target_path=0)],
                m_apb=["csr"],
            ),
            extra=dict(
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t2"], loggers=[dict(offset="0x0")])],
                )
            ),
        ),
        [
            ("r", "m0", 0x00009014, 0x00000000, 3, 0, 0),
            ("errlog_check", "m_apb", 0x00040000, 1, 0, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t2": (0, 0)},
        expected_defaults={"m0": "t2", "m1": "t0", "m2": "t0"},
        errlog_expect=dict(source="m0", target="t2", err_class=1, addr=0x00001014),
    )
    add_sim(
        "unified",
        "u_narrow_only_high_live",
        base_doc(
            "sh_u_nohl",
            [axi4_i("m0", mo=4, aw=16), axi4_i("m1", mo=1), axi4_i("m2", mo=1)],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", flow=0),
                        dict(
                            base="0x00010000",
                            size="0x00001000",
                            flow=0,
                            local_address="0x00002000",
                        ),
                        dict(base="0x00000000", size="0x00001000", flow=1),
                        dict(base="0x00001000", size="0x00001000", flow=1),
                    ],
                    iw=4,
                    flows=2,
                    mo=2,
                )
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0)],
                m1=[dict(target="t0", target_path=1)],
                m2=[dict(target="t0", target_path=0)],
            ),
        ),
        [
            ("w", "m2", 0x00010010, 0xCAFE1111, 0, 0, 0),
            ("r", "m2", 0x00010010, 0xCAFE1111, 0, 0, 0),
            ("r", "m0", 0x00003000, 0x00000000, 3, 0, 0),
        ],
        {"target:t0": (1, 1)},
        expected_defaults={"m0": "t0", "m1": "", "m2": ""},
    )
    # Shadowed ordinary mapping plus live stripe on named default_target.
    add_sim(
        "unified",
        "u_shadow_ord_plus_stripe_def",
        base_doc(
            "sh_u_spsd",
            [axi4_i("m0", dw=64, mo=4, default_target="t0")],
            [
                axi4_t("t0", [dict(base="0x00000000", size="0x00002000")], dw=64, iw=4, mo=4),
                axi4_t(
                    "t1",
                    [
                        dict(base="0x00000000", size="0x00001000"),
                        dict(base="0x00001000", size="0x00001000"),
                    ],
                    dw=64,
                    iw=4,
                    mo=4,
                ),
            ],
            extra=dict(
                address_stripes=[
                    dict(
                        name="str0",
                        base="0x00010000",
                        size="0x00002000",
                        stripe_bytes=64,
                        members=[
                            dict(target="t0", local_address="0x00004000"),
                            dict(target="t1", local_address="0x00004000"),
                        ],
                    )
                ]
            ),
        ),
        [
            ("w", "m0", 0x00000010, 0x11112222, 0, 0, 0),
            ("r", "m0", 0x00000010, 0x11112222, 0, 0, 0),
            ("r", "m0", 0x00008000, 0x00000000, 3, 0, 1),
            ("w", "m0", 0x00010000, 0x33334444, 0, 0, 2),
            ("r", "m0", 0x00010000, 0x33334444, 0, 0, 2),
            ("w", "m0", 0x00010040, 0x55556666, 0, 0, 3),
            ("r", "m0", 0x00010040, 0x55556666, 0, 0, 3),
        ],
        {"target:t0": (1, 1), "target:t1": (2, 2)},
        expected_defaults={"m0": "t0"},
    )
    # Address-table default_target checks across multi-flow shadowing, stripes, and narrow fallback.
    add_sim(
        "unified",
        "u_at_mf_shadow_live",
        base_doc(
            "sh_u_amfs",
            [axi4_i("m0", mo=4), axi4_i("m1", mo=1)],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", flow=0),
                        dict(base="0x00000000", size="0x00001000", flow=1),
                        dict(base="0x00001000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=6,
                ),
                axi4_t("t1", [dict(base="0x00010000", size="0x00010000")], iw=6),
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0), "t1"],
                m1=[dict(target="t0", target_path=1)],
            ),
        ),
        [
            ("w", "m0", 0x00010010, 0x11112222, 0, 0, 0),
            ("r", "m0", 0x00010010, 0x11112222, 0, 0, 0),
            ("r", "m0", 0x00020030, 0x00000000, 3, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t1": (1, 1)},
        expected_defaults={"m0": "t1", "m1": ""},
    )
    add_sim(
        "unified",
        "u_at_shadow_vs_stripe",
        base_doc(
            "sh_u_asvs",
            [axi4_i("m0", mo=4), axi4_i("m1", mo=1)],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", flow=0),
                        dict(base="0x00000000", size="0x00001000", flow=1),
                        dict(base="0x00001000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=6,
                ),
                axi4_t("t1", [], iw=6),
                axi4_t("t2", [], iw=6),
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0), "t1", "t2"],
                m1=[dict(target="t0", target_path=1)],
            ),
            extra=dict(
                address_stripes=[
                    dict(
                        name="s0",
                        base="0x00010000",
                        size="0x00010000",
                        stripe_bytes=256,
                        members=[dict(target="t1"), dict(target="t2")],
                    )
                ]
            ),
        ),
        [
            ("w", "m0", 0x00010010, 0x33334444, 0, 0, 0),
            ("r", "m0", 0x00010010, 0x33334444, 0, 0, 0),
            ("r", "m0", 0x00020030, 0x00000000, 3, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t1": (1, 1), "target:t2": (0, 0)},
        expected_defaults={"m0": "t1", "m1": ""},
    )
    add_sim(
        "unified",
        "u_at_narrow_two_high",
        base_doc(
            "sh_u_anth",
            [axi4_i("m0", mo=4, aw=16), axi4_i("m1", mo=1), axi4_i("m2", mo=1)],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", flow=0),
                        dict(base="0x00020000", size="0x00002000", flow=0),
                        dict(base="0x00000000", size="0x00001000", flow=1),
                        dict(base="0x00001000", size="0x00001000", flow=1),
                    ],
                    flows=2,
                    iw=6,
                ),
                axi4_t(
                    "t1",
                    [
                        dict(base="0x00004000", size="0x00004000", flow=0),
                        dict(base="0x00010000", size="0x00001000", flow=0),
                        dict(base="0x00004000", size="0x00002000", flow=1),
                        dict(base="0x00006000", size="0x00002000", flow=1),
                    ],
                    flows=2,
                    iw=6,
                ),
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0), dict(target="t1", target_path=0)],
                m1=[dict(target="t0", target_path=1), dict(target="t1", target_path=1)],
                m2=[dict(target="t0", target_path=0), dict(target="t1", target_path=0)],
            ),
        ),
        [
            ("w", "m2", 0x00010010, 0x55667788, 0, 0, 0),
            ("r", "m2", 0x00010010, 0x55667788, 0, 0, 0),
            ("r", "m0", 0x00003000, 0x00000000, 3, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t1": (1, 1)},
        expected_defaults={"m0": "t1", "m1": "", "m2": ""},
    )

    # New unified-function branch coverage cases.
    # Step 2 auto-default stripe beats high ordinary mapping on narrow AXI4 + CSR errlog check,
    # and on narrow AXI4-Lite (no packetizer) with unrelated error logging and expired neighbor t1.
    add_sim(
        "unified",
        "u_auto_stripe_hi_ord_errlog",
        base_doc(
            "sh_u_autost",
            [axi4_i("m0", mo=4, aw=16), axi4_i("m1", mo=1), apb4_i("m_apb")],
            [
                axi4_t(
                    "t0",
                    [dict(base="0x00010000", size="0x00001000", local_address="0x00002000")],
                    iw=4,
                    mo=2,
                ),
                axi4_t("t1", [], iw=4, mo=2),
            ],
            connectivity=dict(m0=["t0", "t1"], m1=["t0", "t1"], m_apb=["csr"]),
            extra=dict(
                address_stripes=[
                    dict(
                        name="s0",
                        base="0x00000000",
                        size="0x00002000",
                        stripe_bytes=256,
                        members=[dict(target="t0"), dict(target="t1")],
                    )
                ],
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t0", "t1"], loggers=[dict(offset="0x0")])],
                ),
            ),
        ),
        [
            ("r", "m0", 0x00005014, 0x00000000, 3, 0, 0),
            ("errlog_check", "m_apb", 0x00040000, 1, 0, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t1": (0, 0)},
        expected_defaults={"m0": "t0", "m1": "t0"},
        errlog_expect=dict(source="m0", target="t0", err_class=1, addr=0x00000014),
    )
    add_sim(
        "unified",
        "u_auto_stripe_hi_ord_lite",
        base_doc(
            "sh_u_autolt",
            [lite_i("m0", aw=16), lite_i("m1"), apb4_i("m_obs"), apb4_i("m_apb")],
            [
                axi4_t(
                    "t0",
                    [dict(base="0x00010000", size="0x00001000", local_address="0x00002000")],
                    iw=4,
                    mo=2,
                ),
                axi4_t(
                    "t1",
                    [],
                    iw=4,
                    mo=2,
                    extra=dict(timeout=dict(cycles=16, on_expiry="report")),
                ),
                dict(
                    name="t_obs",
                    clock_domain="main",
                    protocol="apb4",
                    data_width=32,
                    attributes="amba",
                    mappings=[dict(base="0x00020000", size="0x00001000")],
                ),
            ],
            connectivity=dict(m0=["t0", "t1"], m1=["t0", "t1"], m_obs=["t_obs"], m_apb=["csr"]),
            extra=dict(
                address_stripes=[
                    dict(
                        name="s0",
                        base="0x00000000",
                        size="0x00002000",
                        stripe_bytes=256,
                        members=[dict(target="t0"), dict(target="t1")],
                    )
                ],
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t_obs"], loggers=[dict(offset="0x0")])],
                ),
            ),
        ),
        [
            ("stall_r", "m1", 0x00000100, 48, 0, 0, 0),
            ("r", "m0", 0x00005014, 0x00000000, 3, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t1": (1, 0)},
        stall_targets=["t1"],
        expected_defaults={"m0": "t0", "m1": "t0"},
    )
    # Single multi-flow target with stripe + alphabetically earlier watched target a_obs.
    add_sim(
        "unified",
        "u_single_mf_stripe_errlog",
        base_doc(
            "sh_u_mfstr",
            [lite_i("m0"), apb4_i("m_obs"), apb4_i("m_apb")],
            [
                dict(
                    name="a_obs",
                    clock_domain="main",
                    protocol="apb4",
                    data_width=32,
                    attributes="amba",
                    mappings=[dict(base="0x00020000", size="0x00001000")],
                ),
                axi4_t("t0", [], iw=5, flows=2, mo=2),
            ],
            connectivity=dict(m0=["t0"], m_obs=["a_obs"], m_apb=["csr"]),
            extra=dict(
                address_stripes=[
                    dict(
                        name="s0",
                        base="0x00004000",
                        size="0x00002000",
                        stripe_bytes=256,
                        members=[
                            dict(target="t0", flow=0, local_address="0x0"),
                            dict(target="t0", flow=1, local_address="0x1000"),
                        ],
                    )
                ],
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["a_obs"], loggers=[dict(offset="0x0")])],
                ),
            ),
        ),
        [
            ("w", "m0", 0x00004010, 0x1234ABCD, 0, 0, 0),
            ("r", "m0", 0x00004010, 0x1234ABCD, 0, 0, 0),
            ("r", "m0", 0x00008014, 0x00000000, 3, 0, 0),
        ],
        {"target:a_obs": (0, 0), "target:t0": (1, 1)},
        expected_defaults={"m0": "t0", "m_obs": "a_obs"},
    )
    # Dual stripes on same target pair: smallest stripe_bytes wins cleanly even with expired neighbor.
    add_sim(
        "unified",
        "u_dual_stripe_smallest",
        base_doc(
            "sh_u_dualst",
            [lite_i("m0", default_target="t1"), lite_i("m1"), apb4_i("m_obs"), apb4_i("m_apb")],
            [
                axi4_t(
                    "t0",
                    [],
                    iw=4,
                    mo=2,
                    extra=dict(timeout=dict(cycles=16, on_expiry="report")),
                ),
                axi4_t("t1", [], iw=4, mo=2),
                dict(
                    name="t_obs",
                    clock_domain="main",
                    protocol="apb4",
                    data_width=32,
                    attributes="amba",
                    mappings=[dict(base="0x00030000", size="0x00001000")],
                ),
            ],
            connectivity=dict(m0=["t0", "t1"], m1=["t0", "t1"], m_obs=["t_obs"], m_apb=["csr"]),
            extra=dict(
                address_stripes=[
                    dict(
                        name="s_big",
                        base="0x00000000",
                        size="0x00002000",
                        stripe_bytes=512,
                        members=[
                            dict(target="t0", local_address="0x0"),
                            dict(target="t1", local_address="0x0"),
                        ],
                    ),
                    dict(
                        name="s_small",
                        base="0x00008000",
                        size="0x00002000",
                        stripe_bytes=128,
                        members=[
                            dict(target="t0", local_address="0x4000"),
                            dict(target="t1", local_address="0x4000"),
                        ],
                    ),
                ],
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t_obs"], loggers=[dict(offset="0x0")])],
                ),
            ),
        ),
        [
            ("stall_r", "m1", 0x00000000, 48, 0, 0, 0),
            ("r", "m0", 0x00005014, 0x00000000, 3, 0, 0),
        ],
        {"target:t0": (1, 0), "target:t1": (0, 0)},
        stall_targets=["t0"],
        expected_defaults={"m0": "t1", "m1": "t0"},
    )
    # Partially shadowed named default steers into its unshadowed half under error logging.
    add_sim(
        "unified",
        "u_partial_shadow_def_errlog",
        base_doc(
            "sh_u_pshad",
            [apb4_i("m0", default_target="t0"), axi4_i("m1", mo=2), apb4_i("m_obs"), apb4_i("m_apb")],
            [
                axi4_t("t0", [dict(base="0x00000000", size="0x00002000")], iw=5),
                axi4_t(
                    "t1",
                    [dict(base="0x00000000", size="0x00001000")],
                    iw=5,
                    extra=dict(timeout=dict(cycles=16, on_expiry="report")),
                ),
                dict(
                    name="t_obs",
                    clock_domain="main",
                    protocol="apb4",
                    data_width=32,
                    attributes="amba",
                    mappings=[dict(base="0x00030000", size="0x00001000")],
                ),
            ],
            connectivity=dict(m0=["t0", "t1"], m1=["t0", "t1"], m_obs=["t_obs"], m_apb=["csr"]),
            extra=dict(
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t_obs"], loggers=[dict(offset="0x0")])],
                )
            ),
        ),
        [
            ("stall_r", "m1", 0x00000010, 48, 0, 0, 0),
            ("w", "m1", 0x00001010, 0x778899AA, 0, 0, 1),
            ("r", "m1", 0x00001010, 0x778899AA, 0, 0, 1),
            ("apb_r", "m0", 0x00005014, 0x00000000, 1, 0, 0),
        ],
        {"target:t0": (1, 1), "target:t1": (1, 0)},
        stall_targets=["t1"],
        expected_defaults={"m0": "t0", "m1": "t1"},
    )
    # Disjoint overlapping targets: t0 and t1 share no initiator, so t0 stays unshadowed in RTL & table.
    add_sim(
        "unified",
        "u_disjoint_overlap_errlog",
        base_doc(
            "sh_u_disj",
            [axi4_i("m0", mo=4), axi4_i("m1", mo=4), apb4_i("m_apb")],
            [
                axi4_t("t0", [dict(base="0x00000000", size="0x00002000")], iw=4, mo=2),
                axi4_t(
                    "t1",
                    [
                        dict(base="0x00000000", size="0x00001000"),
                        dict(base="0x00001000", size="0x00001000"),
                    ],
                    iw=4,
                    mo=2,
                ),
                axi4_t("t2", [dict(base="0x00004000", size="0x00004000")], iw=4, mo=2),
            ],
            connectivity=dict(m0=["t0", "t2"], m1=["t1"], m_apb=["csr"]),
            extra=dict(
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t0", "t2"], loggers=[dict(offset="0x0")])],
                )
            ),
        ),
        [
            ("w", "m0", 0x00000010, 0x13572468, 0, 0, 0),
            ("r", "m0", 0x00000010, 0x13572468, 0, 0, 0),
            ("r", "m0", 0x00009014, 0x00000000, 3, 0, 0),
            ("errlog_check", "m_apb", 0x00040000, 1, 0, 0, 0),
        ],
        {"target:t0": (1, 1), "target:t1": (0, 0), "target:t2": (0, 0)},
        expected_defaults={"m0": "t0", "m1": "t1"},
        errlog_expect=dict(source="m0", target="t0", err_class=1, addr=0x00001014),
    )
    # 4 KiB-aligned striped local miss vs sub-page striped forced routed miss.
    add_sim(
        "unified",
        "u_stripe_local_4k",
        base_doc(
            "sh_u_stloc",
            [axi4_i("m0", mo=1)],
            [axi4_t("t0", [], iw=4), axi4_t("t1", [], iw=4)],
            extra=dict(
                address_stripes=[
                    dict(
                        name="s0",
                        base="0x00000000",
                        size="0x00002000",
                        stripe_bytes=256,
                        members=[dict(target="t0"), dict(target="t1")],
                    )
                ]
            ),
        ),
        [
            ("w", "m0", 0x00000010, 0x11220001, 0, 0, 0),
            ("r", "m0", 0x00000010, 0x11220001, 0, 0, 0),
            ("r", "m0", 0x00004010, 0x00000000, 3, 0, 0),
        ],
        {"target:t0": (1, 1), "target:t1": (0, 0)},
        expected_defaults={"m0": ""},
    )
    add_sim(
        "unified",
        "u_stripe_subpage_routed",
        base_doc(
            "sh_u_stsub",
            [axi4_i("m0", mo=1)],
            [axi4_t("t0", [], iw=4), axi4_t("t1", [], iw=4)],
            extra=dict(
                address_stripes=[
                    dict(
                        name="s0",
                        base="0x00000200",
                        size="0x00000200",
                        stripe_bytes=128,
                        members=[dict(target="t0"), dict(target="t1")],
                    )
                ]
            ),
        ),
        [
            ("w", "m0", 0x00000210, 0x33440002, 0, 0, 0),
            ("r", "m0", 0x00000210, 0x33440002, 0, 0, 0),
            ("r", "m0", 0x00000010, 0x00000000, 3, 0, 0),
            ("r", "m0", 0x00000500, 0x00000000, 3, 0, 0),
        ],
        {"target:t0": (1, 1), "target:t1": (0, 0)},
        expected_defaults={"m0": "t0"},
    )
    # Striped + address_selectors + narrow aw=16 named default.
    add_sim(
        "unified",
        "u_stripe_selectors_narrow_def",
        base_doc(
            "sh_u_stsel",
            [lite_i("m0", aw=16, default_target="t1"), lite_i("m1")],
            [
                axi4_t("t0", [], iw=4, mo=2),
                axi4_t(
                    "t1",
                    [
                        dict(
                            base="0x00010000",
                            size="0x00001000",
                            local_address="0x00002000",
                            when=dict(boot=True),
                        )
                    ],
                    iw=4,
                    mo=2,
                ),
            ],
            extra=dict(
                address_inputs=[dict(name="boot_pin", width=1, clock_domain="main")],
                address_selectors=[dict(name="boot", equals=dict(boot_pin=1))],
                address_stripes=[
                    dict(
                        name="s0",
                        base="0x00000000",
                        size="0x00002000",
                        stripe_bytes=256,
                        members=[dict(target="t0"), dict(target="t1")],
                    )
                ],
            ),
        ),
        [
            ("pin", "boot_pin", 0, 0, 0, 0, 0),
            ("r", "m0", 0x00005014, 0x00000000, 3, 0, 0),
            ("pin", "boot_pin", 1, 0, 0, 0, 0),
            ("r", "m0", 0x00005014, 0x00000000, 3, 0, 0),
            ("w", "m1", 0x00010010, 0xABCDEF01, 0, 0, 0),
            ("r", "m1", 0x00010010, 0xABCDEF01, 0, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t1": (1, 1)},
        expected_defaults={"m0": "t1", "m1": "t1"},
    )
    # Conditional-only named default preserves mode plane routing across mode toggles with expired neighbor.
    add_sim(
        "unified",
        "u_cond_def_mode_plane",
        base_doc(
            "sh_u_conddef",
            [apb4_i("m0", default_target="t0"), axi4_i("m1", mo=2)],
            [
                axi4_t(
                    "t0",
                    [dict(base="0x00000000", size="0x00001000", when=dict(boot=True))],
                    iw=5,
                ),
                axi4_t(
                    "t1",
                    [dict(base="0x00001000", size="0x00001000")],
                    iw=5,
                    extra=dict(timeout=dict(cycles=16, on_expiry="report")),
                ),
            ],
            connectivity=dict(m0=["t0", "t1"], m1=["t0", "t1"]),
            extra=dict(
                address_inputs=[dict(name="boot_pin", width=1, clock_domain="main")],
                address_selectors=[dict(name="boot", equals=dict(boot_pin=1))],
            ),
        ),
        [
            ("pin", "boot_pin", 0, 0, 0, 0, 0),
            ("stall_r", "m1", 0x00001010, 48, 0, 0, 0),
            ("apb_r", "m0", 0x00000014, 0x00000000, 1, 0, 0),
            ("pin", "boot_pin", 1, 0, 0, 0, 0),
            ("apb_r", "m0", 0x00005014, 0x00000000, 1, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t1": (1, 0)},
        stall_targets=["t1"],
        expected_defaults={"m0": "t0", "m1": "t0"},
    )
    # Rejection check: narrow initiator reaching a stripe above its address width is cleanly rejected.
    add_rej(
        "unified",
        "u_rej_stripe_above_narrow_src",
        base_doc(
            "sh_u_rej_sthi",
            [axi4_i("m0", aw=16, mo=2), axi4_i("m1", mo=2)],
            [axi4_t("t0", [], iw=4), axi4_t("t1", [], iw=4)],
            extra=dict(
                address_stripes=[
                    dict(
                        name="s0",
                        base="0x00010000",
                        size="0x00002000",
                        stripe_bytes=256,
                        members=[dict(target="t0"), dict(target="t1")],
                    )
                ]
            ),
        ),
        "NCL_STRIPE_SHAPE",
        "address_stripes[0]",
    )

    # Non-striped multi-mapping error logging: winning smallest block sets kept mask (AXI4 & APB4).
    add_sim(
        "unified",
        "u_errlog_multi_map_axi4",
        base_doc(
            "sh_u_emaxi",
            [axi4_i("m0", mo=2), apb4_i("m_apb")],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00002000", local_address="0x00000000"),
                        dict(base="0x00004000", size="0x00001000", local_address="0x00002000"),
                    ],
                    iw=4,
                    mo=2,
                ),
                axi4_t("t1", [dict(base="0x00008000", size="0x00008000")], iw=4, mo=2),
            ],
            connectivity=dict(m0=["t0", "t1"], m_apb=["csr"]),
            extra=dict(
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00020000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t0"], loggers=[dict(offset="0x0")])],
                )
            ),
        ),
        [
            ("w", "m0", 0x00000010, 0x11223344, 0, 0, 0),
            ("r", "m0", 0x00000010, 0x11223344, 0, 0, 0),
            ("r", "m0", 0x00005432, 0x00000000, 3, 0, 0),
            ("errlog_check", "m_apb", 0x00020000, 1, 0, 0, 0),
        ],
        {"target:t0": (1, 1), "target:t1": (0, 0)},
        expected_defaults={"m0": "t0"},
        errlog_expect=dict(source="m0", target="t0", err_class=1, addr=0x00000432, reg=0),
    )
    add_sim(
        "unified",
        "u_errlog_multi_map_apb4",
        base_doc(
            "sh_u_emapb",
            [apb4_i("m0"), apb4_i("m_apb")],
            [
                dict(
                    name="t0",
                    clock_domain="main",
                    protocol="apb4",
                    data_width=32,
                    attributes="amba",
                    mappings=[
                        dict(base="0x00000000", size="0x00002000", local_address="0x00000000"),
                        dict(base="0x00004000", size="0x00001000", local_address="0x00002000"),
                    ],
                ),
                dict(
                    name="t1",
                    clock_domain="main",
                    protocol="apb4",
                    data_width=32,
                    attributes="amba",
                    mappings=[dict(base="0x00008000", size="0x00008000")],
                ),
            ],
            connectivity=dict(m0=["t0", "t1"], m_apb=["csr"]),
            extra=dict(
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00020000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t0"], loggers=[dict(offset="0x0")])],
                )
            ),
        ),
        [
            ("apb_w", "m0", 0x00000010, 0x55667788, 0, 0, 0),
            ("apb_r", "m0", 0x00000010, 0x55667788, 0, 0, 0),
            ("apb_r", "m0", 0x00005432, 0x00000000, 1, 0, 0),
            ("errlog_check", "m_apb", 0x00020000, 1, 0, 0, 0),
        ],
        {"target:t0": (1, 1), "target:t1": (0, 0)},
        expected_defaults={"m0": "t0"},
        errlog_expect=dict(source="m0", target="t0", err_class=1, addr=0x00000430, reg=0),
    )
    # Single-flow source reaching two targets masks miss address vs single-destination full address.
    add_sim(
        "unified",
        "u_errlog_two_targets_masked",
        base_doc(
            "sh_u_etwom",
            [axi4_i("m0", mo=2), apb4_i("m_apb")],
            [
                axi4_t("t0", [dict(base="0x00000000", size="0x00001000")], iw=4, mo=2),
                axi4_t("t1", [dict(base="0x00008000", size="0x00008000")], iw=4, mo=2),
            ],
            connectivity=dict(m0=["t0", "t1"], m_apb=["csr"]),
            extra=dict(
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00020000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t0"], loggers=[dict(offset="0x0")])],
                )
            ),
        ),
        [
            ("r", "m0", 0x00005432, 0x00000000, 3, 0, 0),
            ("errlog_check", "m_apb", 0x00020000, 1, 0, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t1": (0, 0)},
        expected_defaults={"m0": "t0"},
        errlog_expect=dict(source="m0", target="t0", err_class=1, addr=0x00000432, reg=0),
    )
    add_sim(
        "unified",
        "u_errlog_single_dest_full",
        base_doc(
            "sh_u_esdf",
            [axi4_i("m0", mo=2), apb4_i("m_apb")],
            [
                axi4_t("t0", [dict(base="0x00000000", size="0x00001000")], iw=4, mo=2),
            ],
            connectivity=dict(m0=["t0"], m_apb=["csr"]),
            extra=dict(
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00020000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t0"], loggers=[dict(offset="0x0")])],
                )
            ),
        ),
        [
            ("r", "m0", 0x00005432, 0x00000000, 3, 0, 0),
            ("errlog_check", "m_apb", 0x00020000, 1, 0, 0, 0),
        ],
        {"target:t0": (0, 0)},
        expected_defaults={"m0": "t0"},
        errlog_expect=dict(source="m0", target="t0", err_class=1, addr=0x00005432, reg=1),
    )
    # Non-power-of-two 12 KiB window on watched target with APB4 and AXI4 misses.
    add_sim(
        "unified",
        "u_errlog_nonpow2_12k",
        base_doc(
            "sh_u_e12k",
            [apb4_i("m0"), axi4_i("m1", mo=2), apb4_i("m_apb")],
            [
                axi4_t("t0", [dict(base="0x00000000", size="0x00003000")], iw=4, mo=2),
                axi4_t("t1", [dict(base="0x00008000", size="0x00008000")], iw=4, mo=2),
            ],
            connectivity=dict(m0=["t0", "t1"], m1=["t0", "t1"], m_apb=["csr"]),
            extra=dict(
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00020000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t0"], loggers=[dict(offset="0x0")])],
                )
            ),
        ),
        [
            ("apb_r", "m0", 0x00005432, 0x00000000, 1, 0, 0),
            ("errlog_check", "m_apb", 0x00020000, 1, 0, 0, 0),
            ("apb_w", "m_apb", 0x00020004, 0x00000001, 0, 0, 0),
            ("r", "m1", 0x00006784, 0x00000000, 3, 0, 0),
            ("errlog_check", "m_apb", 0x00020000, 1, 0, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t1": (0, 0)},
        expected_defaults={"m0": "t0", "m1": "t0"},
        errlog_expect=[
            dict(source="m0", target="t0", err_class=1, addr=0x00000430, reg=0),
            dict(source="m1", target="t0", err_class=1, addr=0x00000784, reg=0),
        ],
    )
    # Narrow 16-bit AXI4 named default with in-range conditional and high unconditional mappings.
    add_sim(
        "unified",
        "u_narrow_cond_uncond_def",
        base_doc(
            "sh_u_ncud",
            [axi4_i("m0", mo=2, aw=16, default_target="t0"), axi4_i("m1", mo=2)],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00000000", size="0x00001000", when=dict(sel=True)),
                        dict(
                            base="0x00010000",
                            size="0x00001000",
                            local_address="0x00001000",
                        ),
                    ],
                    iw=4,
                    mo=2,
                ),
            ],
            extra=dict(
                address_inputs=[dict(name="sel_pin", width=1, clock_domain="main")],
                address_selectors=[dict(name="sel", equals=dict(sel_pin=1))],
            ),
        ),
        [
            ("pin", "sel_pin", 0, 0, 0, 0, 0),
            ("r", "m0", 0x00000010, 0x00000000, 3, 0, 0),
            ("w", "m1", 0x00010010, 0x12345678, 0, 0, 0),
            ("r", "m1", 0x00010010, 0x12345678, 0, 0, 0),
            ("pin", "sel_pin", 1, 0, 0, 0, 0),
            ("w", "m0", 0x00000010, 0x87654321, 0, 0, 0),
            ("r", "m0", 0x00000010, 0x87654321, 0, 0, 0),
            ("r", "m0", 0x00002010, 0x00000000, 3, 0, 0),
        ],
        {"target:t0": (2, 2)},
        expected_defaults={"m0": "t0", "m1": "t0"},
    )
    # Multi-flow target with flow 0 ordinary and flow 1 only in stripe emits CSV/JSON flow column.
    add_sim(
        "unified",
        "u_at_stripe_only_mf_flow_col",
        base_doc(
            "sh_u_smff",
            [axi4_i("m0", mo=2)],
            [
                axi4_t(
                    "t0",
                    [dict(base="0x00000000", size="0x00001000", flow=0)],
                    iw=5,
                    flows=2,
                    mo=2,
                ),
                axi4_t("t1", [], iw=4, mo=2),
            ],
            connectivity=dict(m0=["t0", "t1"]),
            extra=dict(
                address_stripes=[
                    dict(
                        name="s0",
                        base="0x00004000",
                        size="0x00002000",
                        stripe_bytes=256,
                        members=[
                            dict(target="t0", flow=1, local_address="0x00002000"),
                            dict(target="t1", local_address="0x00000000"),
                        ],
                    )
                ]
            ),
        ),
        [
            ("w", "m0", 0x00000010, 0xCAFE0011, 0, 0, 0),
            ("r", "m0", 0x00000010, 0xCAFE0011, 0, 0, 0),
            ("w", "m0", 0x00004010, 0xBEEF0022, 0, 0, 0),
            ("r", "m0", 0x00004010, 0xBEEF0022, 0, 0, 0),
            ("w", "m0", 0x00004110, 0xDEAD0033, 0, 0, 0),
            ("r", "m0", 0x00004110, 0xDEAD0033, 0, 0, 0),
            ("r", "m0", 0x00008010, 0x00000000, 3, 0, 0),
        ],
        {"target:t0": (2, 2), "target:t1": (1, 1)},
        expected_defaults={"m0": "t0"},
    )
    # Narrow named default: ordinary low half shadowed leaving live above 16 bits, picks live stripe.
    add_sim(
        "unified",
        "u_narrow_named_partial_vs_stripe",
        base_doc(
            "sh_u_nnps",
            [
                lite_i("m0", aw=16, default_target="t0"),
                lite_i("m1"),
                lite_i("m2"),
                apb4_i("m_obs"),
                apb4_i("m_apb"),
            ],
            [
                axi4_t(
                    "t0",
                    [dict(base="0x00008000", size="0x00010000", local_address="0x00004000")],
                    iw=4,
                    mo=2,
                ),
                axi4_t(
                    "t1",
                    [
                        dict(base="0x00008000", size="0x00004000"),
                        dict(base="0x0000c000", size="0x00004000"),
                    ],
                    iw=4,
                    mo=2,
                    extra=dict(timeout=dict(cycles=16, on_expiry="report")),
                ),
                axi4_t(
                    "t2",
                    [],
                    iw=4,
                    mo=2,
                    extra=dict(timeout=dict(cycles=16, on_expiry="report")),
                ),
                dict(
                    name="t_obs",
                    clock_domain="main",
                    protocol="apb4",
                    data_width=32,
                    attributes="amba",
                    mappings=[dict(base="0x00020000", size="0x00001000")],
                ),
            ],
            connectivity=dict(
                m0=["t0", "t1", "t2"],
                m1=["t0", "t1", "t2"],
                m2=["t0", "t1", "t2"],
                m_obs=["t_obs"],
                m_apb=["csr"],
            ),
            extra=dict(
                address_stripes=[
                    dict(
                        name="s0",
                        base="0x00000000",
                        size="0x00002000",
                        stripe_bytes=256,
                        members=[
                            dict(target="t0", local_address="0x0"),
                            dict(target="t2", local_address="0x0"),
                        ],
                    )
                ],
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t_obs"], loggers=[dict(offset="0x0")])],
                ),
            ),
        ),
        [
            ("stall_r", "m1", 0x00008010, 48, 0, 0, 0),
            ("stall_r", "m2", 0x00000100, 48, 0, 0, 0),
            ("r", "m0", 0x00005014, 0x00000000, 3, 0, 0),
            ("w", "m0", 0x00005018, 0xA5A55A5A, 3, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t1": (1, 0), "target:t2": (1, 0)},
        stall_targets=["t1", "t2"],
        expected_defaults={"m0": "t0", "m1": "t1", "m2": "t1"},
    )
    # Narrow auto default: ordinary low half shadowed leaving live above 16 bits, picks live stripe.
    add_sim(
        "unified",
        "u_narrow_auto_partial_vs_stripe",
        base_doc(
            "sh_u_naps",
            [axi4_i("m0", mo=4, aw=16), axi4_i("m1", mo=4), axi4_i("m2", mo=4), apb4_i("m_apb")],
            [
                axi4_t(
                    "t0",
                    [
                        dict(base="0x00008000", size="0x00010000", flow=0),
                        dict(base="0x00008000", size="0x00004000", flow=1),
                        dict(base="0x0000c000", size="0x00004000", flow=1),
                    ],
                    iw=5,
                    flows=2,
                    mo=2,
                ),
                axi4_t("t2", [], iw=4, mo=2),
                axi4_t("t3", [], iw=4, mo=2),
            ],
            connectivity=dict(
                m0=[dict(target="t0", target_path=0), "t2", "t3"],
                m1=[dict(target="t0", target_path=1), "t2", "t3"],
                m2=[dict(target="t0", target_path=0)],
                m_apb=["csr"],
            ),
            extra=dict(
                address_stripes=[
                    dict(
                        name="s0",
                        base="0x00000000",
                        size="0x00002000",
                        stripe_bytes=256,
                        members=[dict(target="t2"), dict(target="t3")],
                    )
                ],
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t2", "t3"], loggers=[dict(offset="0x0")])],
                ),
            ),
        ),
        [
            ("r", "m0", 0x00005424, 0x00000000, 3, 0, 0),
            ("errlog_check", "m_apb", 0x00040000, 1, 0, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t2": (0, 0), "target:t3": (0, 0)},
        expected_defaults={"m0": "t2", "m1": "t0", "m2": "t0"},
        errlog_expect=dict(source="m0", target="t2", err_class=1, addr=0x00000024, reg=0),
    )
    # Dual stripes auto-default picks smallest stripe_bytes target and records its 7-bit mask.
    add_sim(
        "unified",
        "u_dual_stripe_auto_errlog",
        base_doc(
            "sh_u_dsae",
            [axi4_i("m0", mo=4), apb4_i("m_apb")],
            [
                axi4_t("t0", [], iw=4, mo=2),
                axi4_t("t1", [], iw=4, mo=2),
            ],
            connectivity=dict(m0=["t0", "t1"], m_apb=["csr"]),
            extra=dict(
                address_stripes=[
                    dict(
                        name="s_big",
                        base="0x00000000",
                        size="0x00002000",
                        stripe_bytes=512,
                        members=[
                            dict(target="t0", local_address="0x0"),
                            dict(target="t1", local_address="0x0"),
                        ],
                    ),
                    dict(
                        name="s_small",
                        base="0x00008000",
                        size="0x00002000",
                        stripe_bytes=128,
                        members=[
                            dict(target="t1", local_address="0x4000"),
                            dict(target="t0", local_address="0x4000"),
                        ],
                    ),
                ],
                error_logging=dict(
                    registers=dict(
                        name="csr", base="0x00040000", size="0x00001000", clock_domain="main"
                    ),
                    logs=[dict(name="l0", watch=["t0", "t1"], loggers=[dict(offset="0x0")])],
                ),
            ),
        ),
        [
            ("r", "m0", 0x00005424, 0x00000000, 3, 0, 0),
            ("errlog_check", "m_apb", 0x00040000, 1, 0, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t1": (0, 0)},
        expected_defaults={"m0": "t1"},
        errlog_expect=dict(source="m0", target="t1", err_class=1, addr=0x00000024, reg=0),
    )

    # ---- Group: wide (64-byte transport word shadowed target with zero start-word stores) ----
    groups["wide"] = []
    add_sim(
        "wide",
        "wide64_shadow_zero_stores",
        base_doc(
            "sh_wide64",
            [
                axi4_i("m0", dw=512, iw=4, mo=8, default_target="t1"),
                axi4_i("m1", dw=512, iw=4, mo=8, default_target="t1"),
            ],
            [
                axi4_t("t0", [dict(base="0x00000000", size="0x00002000")], dw=512, iw=6, mo=8),
                cover_t1(dw=512, iw=6, mo=8),
            ],
            extra=dict(transport=dict(transport_word_bytes=64)),
        ),
        [
            ("w", "m0", 0x00000040, 0x11223344, 0, 0, 0),
            ("r", "m0", 0x00000040, 0x11223344, 0, 0, 0),
            ("w", "m1", 0x00001080, 0x55667788, 0, 0, 0),
            ("r", "m1", 0x00001080, 0x55667788, 0, 0, 0),
            ("r", "m0", 0x00004000, 0x00000000, 3, 0, 0),
        ],
        {"target:t0": (0, 0), "target:t1": (2, 2)},
        extra_check="wide64_zero_stores",
    )

    return groups


def make_tb(mp, ops, expected_counts, *, stall_targets=None):
    stall_set = set(stall_targets or [])
    mod = mp["module"]
    ports = mp["ports"]
    by_ep = {}
    for port in ports:
        by_ep.setdefault(port["endpoint"], {})[port["signal"]] = port

    clk = next(p["name"] for p in ports if p["signal"] == "clock")
    rst = next(p["name"] for p in ports if p["signal"] == "reset_n")

    decls = []
    conns = []
    init_zeros = []
    target_eps = sorted({p["endpoint"] for p in ports if p["endpoint"].startswith("target:")})
    bfm_driven = set()

    for ep in target_eps:
        sigs = by_ep[ep]
        for sname in (
            "arready", "rvalid", "rdata", "rresp", "rlast", "rid",
            "awready", "wready", "bvalid", "bresp", "bid",
            "pready", "prdata", "pslverr",
            "hreadyout", "hready", "hrdata", "hresp",
            "ack", "dat_r", "err",
            "a_ready", "d_valid",
        ):
            if sname in sigs and sigs[sname]["direction"] == "input":
                bfm_driven.add(sigs[sname]["name"])

    for port in ports:
        width = port["width"]
        rng = f"[{width - 1}:0] " if width > 1 else ""
        if port["direction"] == "input":
            decls.append(f"  reg {rng}{port['name']};")
            if port["name"] not in (clk, rst) and port["name"] not in bfm_driven:
                init_zeros.append(f"    {port['name']} = 0;")
        else:
            decls.append(f"  wire {rng}{port['name']};")
        conns.append(f"    .{port['name']}({port['name']})")

    cnt_decls = []
    target_logic = []
    t_idx = {}
    for idx, ep in enumerate(target_eps):
        t_idx[ep] = idx
        sigs = by_ep[ep]
        tag = f"tg{idx}"
        cnt_decls.append(f"  integer {tag}_ar_cnt, {tag}_aw_cnt;")
        if "arvalid" in sigs and "rvalid" in sigs:
            has_id = "arid" in sigs and "rid" in sigs
            has_rlast = "rlast" in sigs
            has_bid = "awid" in sigs and "bid" in sigs
            has_wlast = "wlast" in sigs
            has_arlen = "arlen" in sigs
            has_arsize = "arsize" in sigs
            has_awsize = "awsize" in sigs
            dw = sigs["rdata"]["width"]
            sb = dw // 8
            arw = sigs["araddr"]["width"]
            idw = sigs["arid"]["width"] if has_id else 1
            bidw = sigs["awid"]["width"] if has_bid else 1
            wmask = (1 << 14) - sb
            lines = [
                f"  reg [7:0] {tag}_mem [0:16383];",
                f"  reg {tag}_w_act, {tag}_r_act;",
                f"  reg [{arw - 1}:0] {tag}_w_addr, {tag}_r_addr;",
                f"  reg [{idw - 1}:0] {tag}_r_id;",
                f"  reg [{bidw - 1}:0] {tag}_w_id;",
                f"  reg [7:0] {tag}_r_rem;",
                f"  reg [2:0] {tag}_r_size, {tag}_w_size;",
                f"  integer {tag}_bi, {tag}_init;",
                f"  initial begin",
                f"    for ({tag}_init = 0; {tag}_init < 16384; {tag}_init = {tag}_init + 1)",
                f"      {tag}_mem[{tag}_init] = 8'h{(0x11 + idx * 0x11) & 0xff:02x} ^ {tag}_init[7:0];",
                f"  end",
                f"  always @(posedge {clk} or negedge {rst}) begin",
                f"    if (!{rst}) begin",
                f"      {tag}_ar_cnt <= 0; {tag}_aw_cnt <= 0;",
                f"      {tag}_w_act <= 0; {tag}_r_act <= 0;",
                f"      {tag}_w_addr <= 0; {tag}_r_addr <= 0;",
                f"      {tag}_w_id <= 0; {tag}_r_id <= 0;",
                f"      {tag}_r_rem <= 0; {tag}_r_size <= 0; {tag}_w_size <= 0;",
                f"      {sigs['awready']['name']} <= 1'b1;",
                f"      {sigs['wready']['name']} <= 1'b0;",
                f"      {sigs['bvalid']['name']} <= 1'b0;",
                f"      {sigs['bresp']['name']} <= 0;",
            ]
            if has_bid:
                lines.append(f"      {sigs['bid']['name']} <= 0;")
            lines.extend([
                f"      {sigs['arready']['name']} <= 1'b1;",
                f"      {sigs['rvalid']['name']} <= 1'b0;",
                f"      {sigs['rresp']['name']} <= 0;",
                f"      {sigs['rdata']['name']} <= 0;",
            ])
            if has_id:
                lines.append(f"      {sigs['rid']['name']} <= 0;")
            if has_rlast:
                lines.append(f"      {sigs['rlast']['name']} <= 1'b0;")
            wlast_expr = sigs["wlast"]["name"] if has_wlast else "1'b1"
            arlen_expr = sigs["arlen"]["name"] if has_arlen else "8'd0"
            arsize_expr = sigs["arsize"]["name"] if has_arsize else f"3'd{sb.bit_length() - 1}"
            awsize_expr = sigs["awsize"]["name"] if has_awsize else f"3'd{sb.bit_length() - 1}"
            lines.extend([
                f"    end else begin",
                f"      if ({sigs['bvalid']['name']} && {sigs['bready']['name']})",
                f"        {sigs['bvalid']['name']} <= 1'b0;",
                f"      if (!{tag}_w_act && !{sigs['bvalid']['name']} && {sigs['awvalid']['name']} && {sigs['awready']['name']}) begin",
                f"        {tag}_w_act <= 1'b1;",
                f"        {tag}_w_addr <= {sigs['awaddr']['name']};",
                f"        {tag}_w_size <= {awsize_expr};",
                f"        {tag}_aw_cnt <= {tag}_aw_cnt + 1;",
                f"        {sigs['awready']['name']} <= 1'b0;",
                f"        {sigs['wready']['name']} <= 1'b1;",
            ])
            if has_bid:
                lines.append(f"        {tag}_w_id <= {sigs['awid']['name']};")
            lines.extend([
                f"      end else if ({tag}_w_act && {sigs['wvalid']['name']} && {sigs['wready']['name']}) begin",
                f"        for ({tag}_bi = 0; {tag}_bi < {sb}; {tag}_bi = {tag}_bi + 1) begin",
                f"          if ({sigs['wstrb']['name']}[{tag}_bi])",
                f"            {tag}_mem[({tag}_w_addr[13:0] & 14'h{wmask:04x}) + {tag}_bi] <= {sigs['wdata']['name']}[{tag}_bi*8 +: 8];",
                f"        end",
                f"        {tag}_w_addr <= {tag}_w_addr + (1 << {tag}_w_size);",
                f"        if ({wlast_expr}) begin",
                f"          {tag}_w_act <= 1'b0;",
                f"          {sigs['wready']['name']} <= 1'b0;",
                f"          {sigs['bvalid']['name']} <= 1'b1;",
                f"          {sigs['bresp']['name']} <= 0;",
                f"          {sigs['awready']['name']} <= 1'b1;",
            ])
            if has_bid:
                lines.append(f"          {sigs['bid']['name']} <= {tag}_w_id;")
            lines.extend([
                f"        end",
                f"      end",
            ])
            if ep.split(":", 1)[1] in stall_set:
                lines.extend([
                    f"      if (!{tag}_r_act && {sigs['arvalid']['name']} && {sigs['arready']['name']}) begin",
                    f"        {tag}_r_act <= 1'b1;",
                    f"        {tag}_ar_cnt <= {tag}_ar_cnt + 1;",
                    f"        {sigs['arready']['name']} <= 1'b0;",
                    f"      end",
                    f"    end",
                    f"  end",
                ])
            else:
                lines.extend([
                    f"      if ({sigs['rvalid']['name']} && {sigs['rready']['name']}) begin",
                    f"        if ({tag}_r_rem == 0) begin",
                    f"          {tag}_r_act <= 1'b0;",
                    f"          {sigs['rvalid']['name']} <= 1'b0;",
                    f"          {sigs['arready']['name']} <= 1'b1;",
                ])
                if has_rlast:
                    lines.append(f"          {sigs['rlast']['name']} <= 1'b0;")
                lines.extend([
                    f"        end else begin",
                    f"          {tag}_r_rem <= {tag}_r_rem - 1;",
                    f"          {tag}_r_addr <= {tag}_r_addr + (1 << {tag}_r_size);",
                    f"          for ({tag}_bi = 0; {tag}_bi < {sb}; {tag}_bi = {tag}_bi + 1)",
                    f"            {sigs['rdata']['name']}[{tag}_bi*8 +: 8] <= {tag}_mem[((({tag}_r_addr + (1 << {tag}_r_size)) & 14'h3fff) & 14'h{wmask:04x}) + {tag}_bi];",
                ])
                if has_rlast:
                    lines.append(f"          {sigs['rlast']['name']} <= ({tag}_r_rem == 8'd1);")
                lines.extend([
                    f"        end",
                    f"      end else if (!{tag}_r_act && {sigs['arvalid']['name']} && {sigs['arready']['name']}) begin",
                    f"        {tag}_r_act <= 1'b1;",
                    f"        {tag}_r_addr <= {sigs['araddr']['name']};",
                    f"        {tag}_r_rem <= {arlen_expr};",
                    f"        {tag}_r_size <= {arsize_expr};",
                    f"        {tag}_ar_cnt <= {tag}_ar_cnt + 1;",
                    f"        {sigs['arready']['name']} <= 1'b0;",
                    f"        {sigs['rvalid']['name']} <= 1'b1;",
                    f"        {sigs['rresp']['name']} <= 0;",
                    f"        for ({tag}_bi = 0; {tag}_bi < {sb}; {tag}_bi = {tag}_bi + 1)",
                    f"          {sigs['rdata']['name']}[{tag}_bi*8 +: 8] <= {tag}_mem[({sigs['araddr']['name']}[13:0] & 14'h{wmask:04x}) + {tag}_bi];",
                ])
                if has_id:
                    lines.append(f"        {sigs['rid']['name']} <= {sigs['arid']['name']};")
                if has_rlast:
                    lines.append(f"        {sigs['rlast']['name']} <= ({arlen_expr} == 0);")
                lines.extend([
                    f"      end",
                    f"    end",
                    f"  end",
                ])
            target_logic.extend(lines)
        elif "psel" in sigs:
            paw = sigs["paddr"]["width"]
            ahi = min(paw - 1, 13)
            lines = [
                f"  reg [31:0] {tag}_mem [0:4095];",
                f"  integer {tag}_init;",
                f"  initial begin",
                f"    for ({tag}_init = 0; {tag}_init < 4096; {tag}_init = {tag}_init + 1)",
                f"      {tag}_mem[{tag}_init] = 32'h{(0x20 + idx) << 24:08x} | {tag}_init;",
                f"  end",
                f"  always @(posedge {clk} or negedge {rst}) begin",
                f"    if (!{rst}) begin",
                f"      {tag}_ar_cnt <= 0; {tag}_aw_cnt <= 0;",
            ]
            if "pready" in sigs:
                lines.append(f"      {sigs['pready']['name']} <= 1'b1;")
            if "prdata" in sigs:
                lines.append(f"      {sigs['prdata']['name']} <= 32'h0;")
            if "pslverr" in sigs:
                lines.append(f"      {sigs['pslverr']['name']} <= 1'b0;")
            lines.extend([
                f"    end else begin",
                f"      if ({sigs['psel']['name']} && {sigs['penable']['name']}) begin",
                f"        if ({sigs['pwrite']['name']}) begin",
                f"          {tag}_aw_cnt <= {tag}_aw_cnt + 1;",
                f"          {tag}_mem[{sigs['paddr']['name']}[{ahi}:2]] <= {sigs['pwdata']['name']};",
                f"        end else begin",
                f"          {tag}_ar_cnt <= {tag}_ar_cnt + 1;",
                f"        end",
                f"      end",
                f"      if ({sigs['psel']['name']} && !{sigs['pwrite']['name']})",
                f"        {sigs['prdata']['name']} <= {tag}_mem[{sigs['paddr']['name']}[{ahi}:2]];",
                f"    end",
                f"  end",
            ])
            target_logic.extend(lines)
        elif "hsel" in sigs:
            lines = [
                f"  always @(posedge {clk} or negedge {rst}) begin",
                f"    if (!{rst}) begin",
                f"      {tag}_ar_cnt <= 0; {tag}_aw_cnt <= 0;",
            ]
            if "hreadyout" in sigs:
                lines.append(f"      {sigs['hreadyout']['name']} <= 1'b1;")
            elif "hready" in sigs:
                lines.append(f"      {sigs['hready']['name']} <= 1'b1;")
            if "hrdata" in sigs:
                lines.append(f"      {sigs['hrdata']['name']} <= 32'h0;")
            if "hresp" in sigs:
                lines.append(f"      {sigs['hresp']['name']} <= 0;")
            lines.extend([
                f"    end else begin",
                f"      if ({sigs['hsel']['name']} && {sigs['htrans']['name']}[1]) begin",
                f"        if ({sigs['hwrite']['name']}) {tag}_aw_cnt <= {tag}_aw_cnt + 1;",
                f"        else {tag}_ar_cnt <= {tag}_ar_cnt + 1;",
                f"      end",
                f"    end",
                f"  end",
            ])
            target_logic.extend(lines)
        elif "cyc" in sigs and "stb" in sigs:
            lines = [
                f"  always @(posedge {clk} or negedge {rst}) begin",
                f"    if (!{rst}) begin",
                f"      {tag}_ar_cnt <= 0; {tag}_aw_cnt <= 0;",
                f"      {sigs['ack']['name']} <= 1'b0;",
                f"      {sigs['dat_r']['name']} <= 32'h0;",
            ]
            if "err" in sigs:
                lines.append(f"      {sigs['err']['name']} <= 1'b0;")
            lines.extend([
                f"    end else begin",
                f"      {sigs['ack']['name']} <= {sigs['cyc']['name']} && {sigs['stb']['name']} && !{sigs['ack']['name']};",
                f"      if ({sigs['cyc']['name']} && {sigs['stb']['name']} && !{sigs['ack']['name']}) begin",
                f"        if ({sigs['we']['name']}) {tag}_aw_cnt <= {tag}_aw_cnt + 1;",
                f"        else {tag}_ar_cnt <= {tag}_ar_cnt + 1;",
                f"      end",
                f"    end",
                f"  end",
            ])
            target_logic.extend(lines)
        elif "a_valid" in sigs and "d_valid" in sigs:
            lines = [
                f"  always @(posedge {clk} or negedge {rst}) begin",
                f"    if (!{rst}) begin",
                f"      {tag}_ar_cnt <= 0; {tag}_aw_cnt <= 0;",
                f"      {sigs['a_ready']['name']} <= 1'b1;",
                f"      {sigs['d_valid']['name']} <= 1'b0;",
                f"    end else begin",
                f"      if ({sigs['a_valid']['name']} && {sigs['a_ready']['name']})",
                f"        {tag}_ar_cnt <= {tag}_ar_cnt + 1;",
                f"    end",
                f"  end",
            ]
            target_logic.extend(lines)

    init_eps = sorted({p["endpoint"] for p in ports if p["endpoint"].startswith("initiator:")})
    tasks = []
    for ep in init_eps:
        iname = ep.split(":", 1)[1]
        sigs = by_ep[ep]
        if "awvalid" in sigs:
            aw_w = sigs["awaddr"]["width"]
            dw = sigs["wdata"]["width"]
            sb = dw // 8
            sz = sb.bit_length() - 1
            has_awid = "awid" in sigs
            has_awlen = "awlen" in sigs
            has_awsize = "awsize" in sigs
            has_awburst = "awburst" in sigs
            has_wlast = "wlast" in sigs
            has_mmuv = "awmmuvalid" in sigs
            lines = [
                f"  task {iname}_write;",
                f"    input [31:0] addr;",
                f"    input [31:0] data_lo;",
                f"    input [1:0] want_resp;",
                f"    input mmuv;",
                f"    input [7:0] tid;",
                f"    reg aw_d, w_d, b_d;",
                f"    reg [1:0] got_resp;",
                f"    integer cyc;",
                f"    begin",
                f"      aw_d = 0; w_d = 0; b_d = 0; got_resp = 0; cyc = 0;",
                f"      @(negedge {clk});",
                f"      {sigs['awaddr']['name']} = addr[{aw_w - 1}:0];",
                f"      {sigs['awvalid']['name']} = 1'b1;",
                f"      {sigs['wdata']['name']} = {{{dw}{{1'b0}}}} | data_lo;",
                f"      {sigs['wstrb']['name']} = {{{sb}{{1'b1}}}};",
                f"      {sigs['wvalid']['name']} = 1'b1;",
                f"      {sigs['bready']['name']} = 1'b1;",
            ]
            if has_awid:
                id_w = sigs["awid"]["width"]
                lines.append(f"      {sigs['awid']['name']} = tid[{id_w - 1}:0];")
            if has_awlen:
                lines.append(f"      {sigs['awlen']['name']} = 0;")
            if has_awsize:
                lines.append(f"      {sigs['awsize']['name']} = 3'd{sz};")
            if has_awburst:
                lines.append(f"      {sigs['awburst']['name']} = 2'd1;")
            if has_wlast:
                lines.append(f"      {sigs['wlast']['name']} = 1'b1;")
            if has_mmuv:
                lines.append(f"      {sigs['awmmuvalid']['name']} = mmuv;")
            lines.extend([
                f"      while ((!aw_d || !w_d) && cyc < 400) begin",
                f"        @(posedge {clk}); cyc = cyc + 1;",
                f"        if (!aw_d && {sigs['awvalid']['name']} && {sigs['awready']['name']}) aw_d = 1;",
                f"        if (!w_d && {sigs['wvalid']['name']} && {sigs['wready']['name']}) w_d = 1;",
                f"        if (!b_d && {sigs['bvalid']['name']} && {sigs['bready']['name']}) begin",
                f"          b_d = 1; got_resp = {sigs['bresp']['name']}[1:0];",
                f"        end",
                f"        @(negedge {clk});",
                f"        if (aw_d) {sigs['awvalid']['name']} = 1'b0;",
                f"        if (w_d) {sigs['wvalid']['name']} = 1'b0;",
            ])
            if has_mmuv:
                lines.append(f"        if (aw_d) {sigs['awmmuvalid']['name']} = 1'b0;")
            lines.extend([
                f"      end",
                f"      if (!aw_d || !w_d) begin",
                f'        $display("CHECK_FAIL: TIMEOUT_W {iname} addr=%h", addr);',
                f"        $finish;",
                f"      end",
                f"      cyc = 0;",
                f"      while (!b_d && cyc < 400) begin",
                f"        @(posedge {clk}); cyc = cyc + 1;",
                f"        if ({sigs['bvalid']['name']} && {sigs['bready']['name']}) begin",
                f"          b_d = 1; got_resp = {sigs['bresp']['name']}[1:0];",
                f"        end",
                f"      end",
                f"      if (!b_d) begin",
                f'        $display("CHECK_FAIL: TIMEOUT_B {iname} addr=%h", addr);',
                f"        $finish;",
                f"      end",
                f'      $display("TRACE w {iname} %08h %0d %08h", addr, got_resp, data_lo);',
                f"      if (got_resp !== want_resp) begin",
                f'        $display("CHECK_FAIL: BAD_BRESP {iname} addr=%h got=%0d want=%0d", addr, got_resp, want_resp);',
                f"        $finish;",
                f"      end",
                f"      @(negedge {clk});",
                f"      {sigs['bready']['name']} = 1'b0;",
                f"    end",
                f"  endtask",
            ])
            tasks.extend(lines)
        if "arvalid" in sigs:
            ar_w = sigs["araddr"]["width"]
            dw = sigs["rdata"]["width"]
            sb = dw // 8
            sz = sb.bit_length() - 1
            has_arid = "arid" in sigs
            has_arlen = "arlen" in sigs
            has_arsize = "arsize" in sigs
            has_arburst = "arburst" in sigs
            has_mmuv = "armmuvalid" in sigs
            lines = [
                f"  task {iname}_read;",
                f"    input [31:0] addr;",
                f"    input [31:0] want_lo;",
                f"    input [1:0] want_resp;",
                f"    input mmuv;",
                f"    input [7:0] tid;",
                f"    reg [1:0] got_resp;",
                f"    reg [31:0] got_lo;",
                f"    integer cyc;",
                f"    begin",
                f"      cyc = 0;",
                f"      @(negedge {clk});",
                f"      {sigs['araddr']['name']} = addr[{ar_w - 1}:0];",
                f"      {sigs['arvalid']['name']} = 1'b1;",
                f"      {sigs['rready']['name']} = 1'b1;",
            ]
            if has_arid:
                id_w = sigs["arid"]["width"]
                lines.append(f"      {sigs['arid']['name']} = tid[{id_w - 1}:0];")
            if has_arlen:
                lines.append(f"      {sigs['arlen']['name']} = 0;")
            if has_arsize:
                lines.append(f"      {sigs['arsize']['name']} = 3'd{sz};")
            if has_arburst:
                lines.append(f"      {sigs['arburst']['name']} = 2'd1;")
            if has_mmuv:
                lines.append(f"      {sigs['armmuvalid']['name']} = mmuv;")
            lines.extend([
                f"      @(posedge {clk});",
                f"      while (!({sigs['arvalid']['name']} && {sigs['arready']['name']}) && cyc < 400) begin",
                f"        cyc = cyc + 1; @(posedge {clk});",
                f"      end",
                f"      if (cyc >= 400) begin",
                f'        $display("CHECK_FAIL: TIMEOUT_AR {iname} addr=%h", addr);',
                f"        $finish;",
                f"      end",
                f"      @(negedge {clk});",
                f"      {sigs['arvalid']['name']} = 1'b0;",
            ])
            if has_mmuv:
                lines.append(f"      {sigs['armmuvalid']['name']} = 1'b0;")
            lines.extend([
                f"      cyc = 0;",
                f"      @(posedge {clk});",
                f"      while (!({sigs['rvalid']['name']} && {sigs['rready']['name']}) && cyc < 400) begin",
                f"        cyc = cyc + 1; @(posedge {clk});",
                f"      end",
                f"      if (cyc >= 400) begin",
                f'        $display("CHECK_FAIL: TIMEOUT_R {iname} addr=%h", addr);',
                f"        $finish;",
                f"      end",
                f"      got_resp = {sigs['rresp']['name']}[1:0];",
                f"      got_lo = {sigs['rdata']['name']}[31:0];",
                f'      $display("TRACE r {iname} %08h %0d %08h", addr, got_resp, got_lo);',
                f"      if (got_resp !== want_resp) begin",
                f'        $display("CHECK_FAIL: BAD_RRESP {iname} addr=%h got=%0d want=%0d", addr, got_resp, want_resp);',
                f"        $finish;",
                f"      end",
                f"      if (got_lo !== want_lo) begin",
                f'        $display("CHECK_FAIL: BAD_RDATA {iname} addr=%h got=%08h want=%08h", addr, got_lo, want_lo);',
                f"        $finish;",
                f"      end",
                f"      @(negedge {clk});",
                f"      {sigs['rready']['name']} = 1'b0;",
                f"    end",
                f"  endtask",
                f"  task {iname}_stall_read;",
                f"    input [31:0] addr;",
                f"    input [15:0] wait_cyc;",
                f"    input [7:0] tid;",
                f"    integer cyc;",
                f"    begin",
                f"      cyc = 0;",
                f"      @(negedge {clk});",
                f"      {sigs['araddr']['name']} = addr[{ar_w - 1}:0];",
                f"      {sigs['arvalid']['name']} = 1'b1;",
                f"      {sigs['rready']['name']} = 1'b1;",
            ])
            if has_arid:
                id_w = sigs["arid"]["width"]
                lines.append(f"      {sigs['arid']['name']} = tid[{id_w - 1}:0];")
            if has_arlen:
                lines.append(f"      {sigs['arlen']['name']} = 0;")
            if has_arsize:
                lines.append(f"      {sigs['arsize']['name']} = 3'd{sz};")
            if has_arburst:
                lines.append(f"      {sigs['arburst']['name']} = 2'd1;")
            lines.extend([
                f"      @(posedge {clk});",
                f"      while (!({sigs['arvalid']['name']} && {sigs['arready']['name']}) && cyc < 400) begin",
                f"        cyc = cyc + 1; @(posedge {clk});",
                f"      end",
                f"      if (cyc >= 400) begin",
                f'        $display("CHECK_FAIL: TIMEOUT_STALL_AR {iname} addr=%h", addr);',
                f"        $finish;",
                f"      end",
                f"      @(negedge {clk});",
                f"      {sigs['arvalid']['name']} = 1'b0;",
                f"      repeat (wait_cyc) @(posedge {clk});",
                f"      @(negedge {clk});",
                f"      {sigs['rready']['name']} = 1'b0;",
                f"    end",
                f"  endtask",
            ])
            tasks.extend(lines)
        elif "psel" in sigs:
            pa_w = sigs["paddr"]["width"]
            has_pstrb = "pstrb" in sigs
            lines = [
                f"  task {iname}_apb;",
                f"    input [31:0] addr;",
                f"    input wr;",
                f"    input [31:0] wdata;",
                f"    input [31:0] want_rdata;",
                f"    input want_err;",
                f"    reg got_err;",
                f"    reg [31:0] got_rdata;",
                f"    integer cyc;",
                f"    begin",
                f"      cyc = 0;",
                f"      @(negedge {clk});",
                f"      {sigs['psel']['name']} = 1'b1;",
                f"      {sigs['penable']['name']} = 1'b0;",
                f"      {sigs['pwrite']['name']} = wr;",
                f"      {sigs['paddr']['name']} = addr[{pa_w - 1}:0];",
                f"      {sigs['pwdata']['name']} = wdata;",
            ]
            if has_pstrb:
                lines.append(f"      {sigs['pstrb']['name']} = wr ? 4'hF : 4'h0;")
            lines.extend([
                f"      @(posedge {clk});",
                f"      @(negedge {clk});",
                f"      {sigs['penable']['name']} = 1'b1;",
                f"      @(posedge {clk});",
                f"      while (!{sigs['pready']['name']} && cyc < 400) begin",
                f"        cyc = cyc + 1; @(posedge {clk});",
                f"      end",
                f"      if (cyc >= 400) begin",
                f'        $display("CHECK_FAIL: TIMEOUT_APB {iname} addr=%h", addr);',
                f"        $finish;",
                f"      end",
                f"      got_err = {sigs['pslverr']['name']};",
                f"      got_rdata = {sigs['prdata']['name']};",
                f'      $display("TRACE %s {iname} %08h %0d %08h", wr ? "apb_w" : "apb_r", addr, got_err, wr ? wdata : got_rdata);',
                f"      if (got_err !== want_err) begin",
                f'        $display("CHECK_FAIL: BAD_APB_ERR {iname} addr=%h got=%0d want=%0d", addr, got_err, want_err);',
                f"        $finish;",
                f"      end",
                f"      if (!wr && !want_err && got_rdata !== want_rdata) begin",
                f'        $display("CHECK_FAIL: BAD_APB_DATA {iname} addr=%h got=%08h want=%08h", addr, got_rdata, want_rdata);',
                f"        $finish;",
                f"      end",
                f"      @(negedge {clk});",
                f"      {sigs['psel']['name']} = 1'b0;",
                f"      {sigs['penable']['name']} = 1'b0;",
                f"    end",
                f"  endtask",
                f"  task {iname}_apb_raw;",
                f"    input [31:0] addr;",
                f"    output [31:0] rdata;",
                f"    integer cyc;",
                f"    begin",
                f"      cyc = 0;",
                f"      @(negedge {clk});",
                f"      {sigs['psel']['name']} = 1'b1;",
                f"      {sigs['penable']['name']} = 1'b0;",
                f"      {sigs['pwrite']['name']} = 1'b0;",
                f"      {sigs['paddr']['name']} = addr[{pa_w - 1}:0];",
                f"      {sigs['pwdata']['name']} = 32'h0;",
            ])
            if has_pstrb:
                lines.append(f"      {sigs['pstrb']['name']} = 4'h0;")
            lines.extend([
                f"      @(posedge {clk});",
                f"      @(negedge {clk});",
                f"      {sigs['penable']['name']} = 1'b1;",
                f"      @(posedge {clk});",
                f"      while (!{sigs['pready']['name']} && cyc < 400) begin",
                f"        cyc = cyc + 1; @(posedge {clk});",
                f"      end",
                f"      if (cyc >= 400) begin",
                f'        $display("CHECK_FAIL: TIMEOUT_APB_RAW {iname} addr=%h", addr);',
                f"        $finish;",
                f"      end",
                f"      rdata = {sigs['prdata']['name']};",
                f"      @(negedge {clk});",
                f"      {sigs['psel']['name']} = 1'b0;",
                f"      {sigs['penable']['name']} = 1'b0;",
                f"    end",
                f"  endtask",
            ])
            tasks.extend(lines)

    has_errlog_op = any(op[0] == "errlog_check" for op in ops)
    if has_errlog_op:
        cnt_decls.append("  reg [31:0] err_state, err_addr, err_ext, err_path, err_reg;")
    stim = [
        "  initial begin",
        f"    {clk} = 1'b0;",
        f"    {rst} = 1'b0;",
        *init_zeros,
        f"    repeat (6) @(posedge {clk});",
        f"    @(negedge {clk});",
        f"    {rst} = 1'b1;",
        f"    repeat (4) @(posedge {clk});",
    ]
    for op, target_or_init, addr, data, resp, mmuv, tid in ops:
        if op == "w":
            stim.append(
                f"    {target_or_init}_write(32'h{addr:08x}, 32'h{data:08x}, 2'd{resp}, 1'b{mmuv}, 8'd{tid});"
            )
        elif op == "r":
            stim.append(
                f"    {target_or_init}_read(32'h{addr:08x}, 32'h{data:08x}, 2'd{resp}, 1'b{mmuv}, 8'd{tid});"
            )
        elif op == "stall_r":
            stim.append(
                f"    {target_or_init}_stall_read(32'h{addr:08x}, 16'd{data}, 8'd{tid});"
            )
        elif op == "apb_w":
            stim.append(
                f"    {target_or_init}_apb(32'h{addr:08x}, 1'b1, 32'h{data:08x}, 32'h00000000, 1'b{resp});"
            )
        elif op == "apb_r":
            stim.append(
                f"    {target_or_init}_apb(32'h{addr:08x}, 1'b0, 32'h00000000, 32'h{data:08x}, 1'b{resp});"
            )
        elif op == "errlog_check":
            stim.append(f"    repeat (16) @(posedge {clk});")
            stim.append(f"    {target_or_init}_apb_raw(32'h{addr + 0x04:08x}, err_state);")
            stim.append(f"    {target_or_init}_apb_raw(32'h{addr + 0x08:08x}, err_addr);")
            stim.append(f"    {target_or_init}_apb_raw(32'h{addr + 0x0c:08x}, err_ext);")
            stim.append(f"    {target_or_init}_apb_raw(32'h{addr + 0x10:08x}, err_path);")
            stim.append(f"    {target_or_init}_apb_raw(32'h{addr + 0x14:08x}, err_reg);")
            stim.append(
                '    $display("ERRLOG %08x %08x %08x %08x %08x", err_state, err_addr, err_ext, err_path, err_reg);'
            )
        elif op == "pin":
            pin_sig = next(p["name"] for p in ports if target_or_init in p["name"])
            stim.append(f"    @(negedge {clk}); {pin_sig} = 1'b{addr}; repeat (2) @(posedge {clk});")
    for ep, (want_ar, want_aw) in sorted(expected_counts.items()):
        idx = t_idx[ep]
        tag = f"tg{idx}"
        stim.append(f'    $display("COUNTS {ep} %0d %0d", {tag}_ar_cnt, {tag}_aw_cnt);')
        stim.append(f"    if ({tag}_ar_cnt != {want_ar} || {tag}_aw_cnt != {want_aw}) begin")
        stim.append(
            f'      $display("CHECK_FAIL: BAD_COUNTS {ep} got=%0d,%0d want={want_ar},{want_aw}", {tag}_ar_cnt, {tag}_aw_cnt);'
        )
        stim.append("      $finish;")
        stim.append("    end")
    stim.extend([
        '    $display("ADDRESS_PASS");',
        "    $finish;",
        "  end",
    ])

    lines = [
        "`timescale 1ns/1ps",
        "module tb;",
        *decls,
        *cnt_decls,
        f"  always #5 {clk} = ~{clk};",
        f"  {mod} dut (",
        ",\n".join(conns),
        "  );",
        *target_logic,
        *tasks,
        *stim,
        "endmodule",
        "",
    ]
    return "\n".join(lines)


def run_case(cli, work_dir, case, *, record_only=False):
    cid = case["id"]
    cdir = work_dir / cid
    cdir.mkdir(parents=True, exist_ok=True)
    cfg_path = cdir / "design.yaml"
    gen_dir = cdir / "gen"
    cfg_path.write_text(json.dumps(case["cfg"], indent=2) + "\n", encoding="utf-8")

    cmd = [cli, "generate", str(cfg_path), "--out-dir", str(gen_dir)]
    if case["expect"] == "pass":
        cmd.append("--address-table")
    proc = subprocess.run(
        cmd,
        capture_output=True,
        text=True,
        timeout=60,
    )
    diag_text = (proc.stderr + "\n" + proc.stdout).strip()
    codes = sorted(set(re.findall(r"NCL_[A-Z0-9_]+", diag_text)))
    record = dict(
        id=cid,
        expect=case["expect"],
        returncode=proc.returncode,
        codes=codes,
        stderr=proc.stderr.strip()[:600],
        traces=[],
        counts={},
        address_table_defaults={},
        address_table_header=[],
        address_table_initiators=[],
        errlog_target=None,
        errlogs=[],
        sim_ok=None,
    )

    if case["expect"] == "reject":
        if proc.returncode == 0:
            if not record_only:
                raise AssertionError(f"{cid}: expected rejection {case['code']}, but CLI succeeded")
            return record
        if not record_only:
            if proc.returncode != 1:
                raise AssertionError(f"{cid}: expected clean exit 1, got {proc.returncode}: {diag_text}")
            if case["code"] not in diag_text:
                raise AssertionError(f"{cid}: expected code {case['code']}, got: {diag_text}")
            if case.get("field") and case["field"] not in diag_text:
                raise AssertionError(f"{cid}: expected field {case['field']}, got: {diag_text}")
            if gen_dir.exists() and any(gen_dir.iterdir()):
                raise AssertionError(f"{cid}: unexpected files written on rejection")
        print(f"REJECT_OK {cid} rc={proc.returncode} codes={','.join(codes)}", flush=True)
        return record

    if proc.returncode != 0:
        if record_only:
            print(f"GEN_FAIL {cid} rc={proc.returncode} codes={','.join(codes)}", flush=True)
            return record
        raise AssertionError(f"{cid}: CLI failed rc={proc.returncode}: {diag_text}")

    map_files = sorted(gen_dir.glob("*.map.json"))
    assert map_files, f"{cid}: no .map.json emitted"
    mp = json.loads(map_files[0].read_text(encoding="utf-8"))

    at_json_files = sorted(gen_dir.glob("*.address_table.json"))
    at_csv_files = sorted(gen_dir.glob("*.address_table.csv"))
    assert at_json_files and at_csv_files, f"{cid}: missing address_table outputs"
    at_json = json.loads(at_json_files[0].read_text(encoding="utf-8"))
    csv_lines = [
        ln
        for ln in at_csv_files[0].read_text(encoding="utf-8").splitlines()
        if ln and not ln.startswith("#")
    ]
    csv_parsed = list(csv.reader(csv_lines))
    assert csv_parsed, f"{cid}: empty CSV address table"
    csv_header = csv_parsed[0]
    csv_rows = list(csv.DictReader(csv_lines))
    at_defaults = {init["name"]: init["default_target"] for init in at_json["initiators"]}
    record["address_table_defaults"] = at_defaults
    record["address_table_header"] = csv_header
    record["address_table_initiators"] = at_json["initiators"]
    if not record_only:
        expect_flows = any(
            row.get("flow", 0) > 0
            for row in mp["definition"].get("targets", [])
            if "stripe" not in row
        ) or any(
            m.get("flow", 0) > 0
            for s in mp["definition"].get("stripes", [])
            for m in s.get("members", [])
        )
        assert ("flow" in csv_header) == expect_flows, (
            f"{cid}: CSV flow column mismatch: header={csv_header}, expect_flows={expect_flows}"
        )
        for raw_row in csv_parsed[1:]:
            assert len(raw_row) == len(csv_header), (
                f"{cid}: CSV column count mismatch: {len(raw_row)} != {len(csv_header)} ({raw_row})"
            )
        row_idx = 0
        local_misses = set(mp["definition"].get("local_decode_misses", []))
        named_defaults = mp["definition"].get("default_targets", {})
        for init in at_json["initiators"]:
            iname = init["name"]
            actual_def = init["default_target"]
            if iname in local_misses:
                assert actual_def == "", (
                    f"{cid}: local-miss initiator {iname} has address_table default_target={actual_def!r}"
                )
            if iname in named_defaults:
                assert actual_def == named_defaults[iname], (
                    f"{cid}: named default_target mismatch for {iname}: "
                    f"table={actual_def!r} map={named_defaults[iname]!r}"
                )
            for w in init["windows"]:
                if w.get("kind") == "stripe":
                    want_flag = any(m["target"] == actual_def for m in w["members"])
                else:
                    want_flag = bool(actual_def) and w["target"] == actual_def
                    assert ("flow" in w) == expect_flows, (
                        f"{cid}: JSON ordinary window flow field mismatch: {w} (expect_flows={expect_flows})"
                    )
                assert w["default_target"] is want_flag, (
                    f"{cid}: window default_target flag mismatch for {iname}: {w}"
                )
                assert row_idx < len(csv_rows), f"{cid}: CSV shorter than JSON address table"
                crow = csv_rows[row_idx]
                row_idx += 1
                assert crow["initiator"] == iname and crow["default_target"] == (
                    "true" if want_flag else "false"
                ), f"{cid}: CSV row mismatch for {iname}: {crow}"
        assert row_idx == len(csv_rows), f"{cid}: CSV longer than JSON address table"
        if case.get("expected_defaults"):
            for iname, want_def in case["expected_defaults"].items():
                assert at_defaults.get(iname) == want_def, (
                    f"{cid}: address_table default_target[{iname}]={at_defaults.get(iname)!r}, "
                    f"expected {want_def!r}"
                )

    if case.get("extra_check") == "wide64_zero_stores":
        wsw = {
            entry["target"]: entry["stores"]
            for entry in mp.get("network", {}).get("wrap_start_words", [])
        }
        record["wrap_start_words"] = wsw
        if not record_only:
            assert wsw.get("t0") == 0, f"{cid}: expected t0 stores=0, got {wsw}"
            assert wsw.get("t1") == 6, f"{cid}: expected t1 stores=6, got {wsw}"

    vfiles = sorted(gen_dir.glob("*.v"))
    assert vfiles, f"{cid}: no .v files emitted"
    top_v = gen_dir / f"{mp['module']}.v"
    ordered = ([top_v] if top_v.is_file() else []) + [v for v in vfiles if v != top_v]
    rtl_text = "\n".join(v.read_text(encoding="utf-8") for v in ordered)
    (cdir / "network.v").write_text(rtl_text, encoding="utf-8")
    (cdir / "tb.sv").write_text(
        make_tb(mp, case["ops"], case["counts"], stall_targets=case.get("stall_targets")),
        encoding="utf-8",
    )

    sim = Simulation(cdir, "network.v", run_timeout=120)
    res = sim.run()
    errlog_raws = []
    for line in res.stdout.splitlines():
        if line.startswith("TRACE "):
            record["traces"].append(line.split()[1:])
        elif line.startswith("COUNTS "):
            parts = line.split()
            record["counts"][parts[1]] = [int(parts[2]), int(parts[3])]
        elif line.startswith("ERRLOG "):
            parts = line.split()
            errlog_raws.append(tuple(int(x, 16) for x in parts[1:6]))
    record["sim_ok"] = res.returncode == 0
    if res.returncode != 0 and not record_only:
        raise AssertionError(f"{cid}: simulation failed:\n{res.stdout[-2000:]}")
    for st, ad, ex, pa, rg in errlog_raws:
        held = st & 1
        err_class = (st >> 4) & 0xF
        tgt_idx = (pa >> 16) & 0xFF
        full_addr = ad | ((ex & 0xFFFF) << 32)
        tgt_name = None
        for ev in mp["definition"].get("error_logs", {}).values():
            inv = {v: k for k, v in ev.get("endpoint_values", {}).get("target", {}).items()}
            if held and tgt_idx in inv:
                tgt_name = inv[tgt_idx]
        record["errlogs"].append(
            dict(
                held=held,
                err_class=err_class,
                addr=full_addr,
                addr_lo=ad,
                ext=ex,
                path=pa,
                reg=rg,
                target=tgt_name,
            )
        )
    if record["errlogs"]:
        record["errlog_target"] = record["errlogs"][0]["target"]
    if not record_only and case.get("errlog_expect"):
        raw_exp = case["errlog_expect"]
        exps = raw_exp if isinstance(raw_exp, list) else [raw_exp]
        assert len(record["errlogs"]) == len(exps), (
            f"{cid}: expected {len(exps)} ERRLOG reads, got {len(record['errlogs'])}"
        )
        for idx_e, (got, exp) in enumerate(zip(record["errlogs"], exps)):
            assert got["held"] == 1, f"{cid}[{idx_e}]: expected error log held=1, got {got}"
            assert got["err_class"] == exp["err_class"], (
                f"{cid}[{idx_e}]: expected err_class={exp['err_class']}, got {got}"
            )
            assert got["target"] == exp["target"], (
                f"{cid}[{idx_e}]: RTL errlog target={got['target']!r}, expected {exp['target']!r}"
            )
            assert got["target"] == at_defaults.get(exp["source"]), (
                f"{cid}[{idx_e}]: RTL errlog target={got['target']!r} != "
                f"address_table[{exp['source']}]={at_defaults.get(exp['source'])!r}"
            )
            if "addr" in exp:
                assert got["addr"] == exp["addr"], (
                    f"{cid}[{idx_e}]: RTL errlog addr=0x{got['addr']:08x}, "
                    f"expected 0x{exp['addr']:08x}"
                )
            if "reg" in exp:
                assert got["reg"] == exp["reg"], (
                    f"{cid}[{idx_e}]: RTL errlog reg={got['reg']}, expected {exp['reg']}"
                )
    print(
        f"SIM_{'OK' if record['sim_ok'] else 'FAIL'} {cid} ops={len(record['traces'])}",
        flush=True,
    )
    return record


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True)
    parser.add_argument("--group", required=True)
    parser.add_argument("--work", required=True)
    parser.add_argument("--trace-out")
    parser.add_argument("--record-only", action="store_true")
    args = parser.parse_args()

    groups = build_groups()
    if args.group == "all":
        selected = [c for cases in groups.values() for c in cases]
    else:
        if args.group not in groups:
            raise SystemExit(f"Unknown group: {args.group}")
        selected = groups[args.group]

    work_dir = Path(args.work)
    work_dir.mkdir(parents=True, exist_ok=True)
    records = []
    for case in selected:
        records.append(run_case(args.cli, work_dir, case, record_only=args.record_only))

    if args.trace_out:
        Path(args.trace_out).write_text(json.dumps(records, indent=2) + "\n", encoding="utf-8")
    print(f"SHADOWED_MAPPINGS_PASS group={args.group} cases={len(records)}", flush=True)


if __name__ == "__main__":
    main()
