"""Check exclusive read/write associations at a target with one outstanding request."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile

from sim_engine import Simulation, generated_rtl


def configuration(capacity, narrow):
    cfg = {
        "schema_version": 10, "name": "exclusive_ids", "address_width": 32,
        "reset_ports": [{"name": "reset_n"}], "test_ports": [{"name": "test"}],
        "clock_domains": [{"name": "main", "clock_port": "clk_main",
                           "reset_port": "reset_n", "test_port": "test"}],
        "initiators": [{"name": "s0", "clock_domain": "main", "protocol": "axi4",
                        "user_flags": {"owner": 0}, "data_width": 32,
                        "len_width": 8, "id_width": 2, "max_outstanding": capacity}],
        "targets": [{"name": "t0", "clock_domain": "main", "protocol": "axi4",
                     "data_width": 32, "len_width": 8, "attributes": "amba",
                     "exclusive": "target", "exclusive_owner_flags": ["owner"],
                     "max_outstanding": capacity, "mappings": [{"base": "0x0", "size": "0x10000"}]}],
        "transport": {"user_flags": ["owner"], "max_outstanding": capacity, "transport_word_bytes": 4},
        "connectivity": "all", "output": {"backend": "verilog", "language": "verilog_2001"},
    }
    if narrow:
        cfg["targets"][0]["id_width"] = 1
        cfg["initiators"][0].update(user_width=1, user_flags={"owner": "user[0]"})
    return cfg


def bench(mapping, narrow):
    ports = []
    init = []
    for port in mapping["ports"]:
        name = port["name"]
        drive = port["direction"] == "input"
        ports.append(f"{'reg' if drive else 'wire'} [{port['width'] - 1}:0] {name};")
        if drive and name != "clk_main":
            init.append(f"    {name} = 0;")
    change_owner = """
    // Another flag value is another owner, also with the same initiator ID.
    reserve(0, 'h8000);
    nl_i_s0_aruser = 1;
    reserve(0, 'h9000);
    complete(0, 'h8000, 1);
    nl_i_s0_awuser = 1;
    complete(0, 'h9000, 1);
    if (reads != 11 || writes != 6) $fatal(1, "ASSERT_FAIL: owner flag");
""" if narrow else ""
    return f"""`timescale 1ns/1ps
module tb;
{chr(10).join(ports)}
{mapping['module']} dut (.*);
initial clk_main = 0;
always #5 clk_main = !clk_main;
initial #50000 $fatal(1, "ASSERT_FAIL: progress");

localparam NARROW = {int(narrow)};
reg [31:0] monitor [0:15];
reg [15:0] valid = 0;
integer reads = 0, writes = 0, mismatches = 0;
reg aw_seen = 0, w_seen = 0;
always @(posedge clk_main) if (reset_n) begin
    if (nl_t_t0_rvalid && nl_t_t0_rready) nl_t_t0_rvalid <= 0;
    if (nl_t_t0_bvalid && nl_t_t0_bready) nl_t_t0_bvalid <= 0;
    if (nl_t_t0_arvalid && nl_t_t0_arready) begin
        if (nl_t_t0_arlock) begin
            monitor[nl_t_t0_arid] <= nl_t_t0_araddr;
            valid[nl_t_t0_arid] <= 1;
        end
        reads <= reads + 1;
        nl_t_t0_rid <= nl_t_t0_arid;
        nl_t_t0_rvalid <= 1;
        nl_t_t0_rlast <= 1;
        nl_t_t0_rresp <= nl_t_t0_arlock;
    end
    if (nl_t_t0_awvalid && nl_t_t0_awready) begin
        if (!nl_t_t0_awlock) $fatal(1, "ASSERT_FAIL: AWLOCK");
        if (!valid[nl_t_t0_awid] || monitor[nl_t_t0_awid] != nl_t_t0_awaddr) begin
            mismatches <= mismatches + 1;
            nl_t_t0_bresp <= 0;
        end else nl_t_t0_bresp <= 1;
        valid[nl_t_t0_awid] <= 0;
        nl_t_t0_bid <= nl_t_t0_awid;
        writes <= writes + 1;
        aw_seen <= 1;
    end
    if (nl_t_t0_wvalid && nl_t_t0_wready) w_seen <= 1;
    if (aw_seen && w_seen) begin
        nl_t_t0_bvalid <= 1;
        aw_seen <= 0;
        w_seen <= 0;
    end
end

task automatic reserve(input [1:0] id, input [31:0] addr);
begin
    nl_i_s0_arid = id;
    nl_i_s0_araddr = addr;
    nl_i_s0_arvalid = 1;
    do @(posedge clk_main); while (!nl_i_s0_arready);
    @(negedge clk_main);
    nl_i_s0_arvalid = 0;
    do @(posedge clk_main); while (!nl_i_s0_rvalid);
    if (nl_i_s0_rid != id || nl_i_s0_rresp != nl_i_s0_arlock || !nl_i_s0_rlast)
        $fatal(1, "ASSERT_FAIL: exclusive read");
    @(negedge clk_main);
end
endtask

task automatic complete(input [1:0] id, input [31:0] addr, input success);
begin
    nl_i_s0_awid = id;
    nl_i_s0_awaddr = addr;
    nl_i_s0_awvalid = 1;
    nl_i_s0_wvalid = 1;
    fork
        begin
            do @(posedge clk_main); while (!nl_i_s0_awready);
            @(negedge clk_main);
            nl_i_s0_awvalid = 0;
        end
        begin
            do @(posedge clk_main); while (!nl_i_s0_wready);
            @(negedge clk_main);
            nl_i_s0_wvalid = 0;
        end
    join
    do @(posedge clk_main); while (!nl_i_s0_bvalid);
    if (mismatches != 0) $fatal(1, "ASSERT_FAIL: target pairing");
    if (nl_i_s0_bid != id || nl_i_s0_bresp != success)
        $fatal(1, "ASSERT_FAIL: exclusive write");
    @(negedge clk_main);
end
endtask

initial begin
{chr(10).join(init)}
    nl_t_t0_awready = 1;
    nl_t_t0_wready = 1;
    nl_t_t0_arready = 1;
    nl_i_s0_awlock = 1;
    nl_i_s0_arlock = 1;
    nl_i_s0_arsize = 2;
    nl_i_s0_awsize = 2;
    nl_i_s0_arburst = 1;
    nl_i_s0_awburst = 1;
    nl_i_s0_wlast = 1;
    nl_i_s0_wstrb = 15;
    nl_i_s0_rready = 1;
    nl_i_s0_bready = 1;
    repeat (5) @(negedge clk_main);
    reset_n = 1;
    repeat (5) @(negedge clk_main);
    reserve(3, 'h800);
    complete(3, 'h800, 1);
    $display("SINGLE_ID_PASS");
    reserve(0, 'h1000);
    reserve(2, 'h2000);
    reserve(1, 'h3000);
    nl_i_s0_arlock = 0;
    reserve(1, 'h4000);
    nl_i_s0_arlock = 1;
    complete(0, 'h1000, !NARROW);
    complete(1, 'h3000, 1);
    complete(2, 'h2000, !NARROW);
    // Address equality alone cannot identify the reader.
    reserve(2, 'h5000);
    reserve(3, 'h5000);
    if (NARROW) complete(2, 'h5000, 0);
    complete(3, 'h5000, 1);
    // A new exclusive read may replace an abandoned one.
    reserve(1, 'h6000);
    reserve(1, 'h7000);
    complete(1, 'h7000, 1);
    if (reads != 9 || writes != (NARROW ? 4 : 6)) $fatal(1, "ASSERT_FAIL: transaction counts");
{change_owner}
    $display("NOCLOOM_PASS exclusive target IDs");
    $finish;
end
endmodule
"""


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    for capacity in (1, 4):
        for narrow in (False, True):
            run(args, capacity, narrow)


def run(args, capacity, narrow):
    work = Path(tempfile.mkdtemp(prefix="run-", dir=args.work.resolve()))
    path = work / "config.yaml"
    path.write_text(json.dumps(configuration(capacity, narrow)) + "\n")
    rtl = work / "rtl"
    subprocess.run([args.cli, "generate", str(path), "--out-dir", str(rtl)],
                   check=True, timeout=120)
    mapping = json.loads(next(rtl.glob("*.map.json")).read_text())
    (work / "network.v").write_text(generated_rtl(rtl / (mapping["module"] + ".v")))
    (work / "tb.sv").write_text(bench(mapping, narrow))
    result = Simulation(work, "network.v", compile_timeout=300, run_timeout=120).run()
    assert result.returncode == 0 and "NOCLOOM_PASS" in result.stdout, result.stdout[-3000:]
    field = mapping["definition"]["target_ids"]["ports"]["t0"]["exclusive"]
    assert field["policy"] == ("checked_owner_flags" if narrow else "source_and_id")
    if not narrow:
        assert field["sources"] == {"s0": 0} and field["axid_bits"] == 2


if __name__ == "__main__":
    main()
