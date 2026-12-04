"""Configuration checks of the width-conversion networks that the
transaction cases (width_stress.py) do not judge: the map records a target
that keeps several bursts and merges them."""

import importlib.util
import json
from pathlib import Path


def stress_config(mode):
    path = Path(__file__).resolve().parent / "width_stress.py"
    spec = importlib.util.spec_from_file_location("nlv_config_stress_" + mode, path)
    module = importlib.util.module_from_spec(spec)
    module.PARAMS = dict(mode=mode)
    spec.loader.exec_module(module)
    return module.configuration(False)


def merge_contexts(mapping, out, peers):
    definition = mapping["definition"]
    assert definition["outstanding"]["targets"]["t0"] == 4, definition.get("outstanding")
    pool = definition["contract"]["target_outstanding"]
    assert "joined_R_selects_oldest_source_ID_per_word" in pool["merge_contexts"]
    assert "single_entry_on_final_response_multi_entry_cycle_after_final_response" in pool["pool"]


CASES = [
    dict(name="target_merge_id16", config=stress_config("target_merge_id16"), expect="accept",
         check=merge_contexts),
]


def check_single_merger(mapping, out, peers):
    bundle = json.loads(next(out.glob("*.bundle.json")).read_text())
    for result in (mapping, bundle):
        pool = result["definition"]["contract"]["target_outstanding"]
        assert "merge_contexts" not in pool


single_merger = dict(schema_version=10, name="single_merger", address_width=32,
    reset_ports=[dict(name="reset_n")], test_ports=[dict(name="test")],
    clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n", test_port="test")],
    transport=dict(data_width=64),
    initiators=[dict(name=name, clock_domain="main", protocol="axi4", data_width=width,
                     id_width=2, len_width=8) for name, width in (("narrow", 32), ("wide", 64))],
    targets=[dict(name=name, clock_domain="main", protocol="axi4", data_width=64, id_width=2,
                  len_width=length, max_outstanding=count, attributes="amba",
                  mappings=[dict(base=base, size="0x1000")])
             for name, length, count, base in (("slots", 8, 4, "0x0"), ("apath", 4, 1, "0x1000"))],
    connectivity=dict(narrow=["apath"], wide=["slots"]),
    output=dict(backend="verilog", language="verilog_2001"))
CASES.append(dict(name="single_merger_with_separate_slot_target", config=single_merger,
                  expect="accept", check=check_single_merger))
