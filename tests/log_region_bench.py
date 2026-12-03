"""Check physical entry numbers and APB register access on wide addresses."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess

from axi5_mmu_bench import generate_network, sv_decls
from cross_hardware_sim import simulate


def definition(width):
    def port(name):
        return dict(name=name, clock_domain="main", protocol="apb4", data_width=32)

    local = 0x1000
    return dict(
        schema_version=10, name="log_region", address_width=width, clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n")],
        initiators=[dict(**port(name), address_width=32) for name in ("cfg", "cpu")],
        targets=[dict(**port("ram"), attributes="amba", address_width=32, mappings=[
            dict(base="0x8000", size="0x1000"),
            dict(base="0x20000", size="0x4000", local_address="0x10000"),
            dict(base="0x22000", size="0x1000", local_address="0x20000"),
        ])],
        connectivity=dict(cfg=["csr"], cpu=["ram"]),
        error_logging=dict(
            registers=dict(name="csr", clock_domain="main", base="0x300000",
                           size="0x10000", local_address=hex(local)),
            logs=[dict(name="fault", watch=["ram"], whole_record=True,
                       loggers=[dict(offset=hex(local + 0x40))])]),
        output=dict(backend="verilog", language="verilog_2001"),
    )


def access_task(name, width):
    port = f"nl_i_{name}"
    return f"""
task automatic {name}(input w, input [{width - 1}:0] address,
                      input [31:0] data, input error, output reg [31:0] value);
  @(negedge clk_main);
  {port}_paddr = address; {port}_pwrite = w; {port}_psel = 1;
  {port}_penable = 0; {port}_pwdata = data; {port}_pstrb = w ? 4'hf : 0;
  @(negedge clk_main);
  {port}_penable = 1;
  @(posedge clk_main);
  while ({port}_pready !== 1'b1) @(posedge clk_main);
  if ({port}_pslverr !== error) $fatal(1, "{name} error at %h", address);
  value = {port}_prdata;
  @(negedge clk_main);
  {port}_psel = 0; {port}_penable = 0;
endtask
"""


def check_regions(cli, work, width):
    cfg = definition(width)
    ports = generate_network(cli, work, cfg["name"], cfg)
    mapping = json.loads((work / "generated/nocloom_log_region.map.json").read_text())
    log = mapping["definition"]["error_logs"]["fault"]
    by_base = {entry["base"]: entry["entry"] for entry in log["entries"]["ram"]}
    miss = log["miss_values"]["cpu"]["entry"]
    assert miss not in by_base.values()
    assert set(log["reachable_entries"]["cpu"]["ram"]) == set(by_base.values())
    regs = mapping["definition"]["log_registers"]["csr"]
    bank = int(cfg["error_logging"]["registers"]["base"], 0) + 0x40
    fields = {field["name"]: field for field in regs["registers"]}

    def register(name):
        return f"32'h{bank + fields[name]['offset']:x}"

    def field(name):
        meta = fields[name]
        return f"value[{meta['lsb']} +: {meta['width']}]"

    transactions = []
    for address, local, entry, kind in (
        (0x8004, 0x4, by_base[0x8000], 2),
        (0x20034, 0x10034, by_base[0x20000], 2),
        (0x22034, 0x20034, by_base[0x22000], 2),
        (0x23034, 0x13034, by_base[0x20000], 2),
        (0x50034, None, miss, 1),
    ):
        hits = int(local is not None)
        transactions.append(f"""
  target_accesses = 0;
  cpu(0, 32'h{address:x}, 0, 1, value);
  if (target_accesses !== {hits} || ({hits} && target_address !== 32'h{(local or 0):x}))
    $fatal(1, "target access for {address:x}: %d %h", target_accesses, target_address);
  repeat (16) @(negedge clk_main);
  cfg(0, {register('record_held')}, 0, 0, value);
  if ({field('record_held')} !== 1 || {field('record_class')} !== {kind})
    $fatal(1, "error class for {address:x}: %h", value);
  cfg(0, {register('record_entry')}, 0, 0, value);
  if ({field('record_entry')} !== {entry}) $fatal(1, "entry for {address:x}: %h", value);
  cfg(0, {register('record_address_low')}, 0, 0, value);
  if (value !== 32'h{address:x}) $fatal(1, "address for {address:x}: %h", value);
  cfg(1, {register('record_held')}, 32'h{1 << fields['record_held']['lsb']:x}, 0, value);
""")
    declarations, initialize, connections = sv_decls(ports)
    (work / "tb.sv").write_text(f"""`timescale 1ns/1ps
module tb;
reg clk_main = 0;
always #5 clk_main = ~clk_main;
{declarations}
nocloom_log_region dut({connections});
{access_task('cfg', 32)}
{access_task('cpu', 32)}
integer target_accesses;
reg [31:0] target_address, value;
always @(posedge clk_main)
  if (nl_t_ram_psel && nl_t_ram_penable) begin
    target_accesses = target_accesses + 1;
    target_address = nl_t_ram_paddr;
  end
initial begin
  {initialize}
  reset_n = 0;
  nl_t_ram_pready = 1; nl_t_ram_pslverr = 1;
  repeat (6) @(negedge clk_main);
  reset_n = 1;
  repeat (6) @(negedge clk_main);
  {''.join(transactions)}
  $display("CHECK_PASS");
  $finish;
end
initial begin #30000; $fatal(1, "timeout"); end
endmodule
""")
    assert simulate(work, work / "cache") == 0, (work / "simulation.log").read_text()


def check_wide_window(cli, work):
    cfg = definition(48)
    source = work / "invalid.yaml"
    for field, value in (("size", "0x200000000"), ("local_address", "0xffff1000")):
        window = cfg["error_logging"]["registers"]
        old = window[field]
        window[field] = value
        source.write_text(json.dumps(cfg))
        window[field] = old
        result = subprocess.run([cli, "validate", str(source)], capture_output=True,
                                text=True, timeout=30)
        assert result.returncode == 1, result
        assert "NCL_ENDPOINT_ADDRESS_WIDTH" in result.stderr, result.stderr
        assert f"error_logging.registers.{field}" in result.stderr, result.stderr


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    with ThreadPoolExecutor(max_workers=3) as workers:
        cases = [workers.submit(check_regions, args.cli, args.work / str(bits), bits)
                 for bits in (32, 33, 48)]
        for case in cases:
            case.result()
    check_wide_window(args.cli, args.work)
