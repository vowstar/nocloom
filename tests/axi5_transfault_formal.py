"""Formal check of the AXI5 initiator read TRANSFAULT all-or-none rule (IHI 0022 Issue L A13.6.4).

Proves on the generated 3-bit AXI5 initiator RTL (both single-outstanding and multi-outstanding)
that:
  1. After a non-TRANSFAULT first beat of a read burst, no later beat of that burst leaves the
     initiator with RRESP == TRANSFAULT (3'b101).
  2. After a TRANSFAULT first beat of a read burst, every later beat of that burst leaves the
     initiator with RRESP == TRANSFAULT (3'b101) and RDATA == 0.
Also covers both split-order downgrade and force traces so neither property holds vacuously.
"""
import argparse
import os
from pathlib import Path
import re
import signal
import subprocess
import tempfile


def build_harness(ports, module, multi):
    inputs, wires, conns = [], [], []
    for name, width, incoming in ports:
        if name == "nl_clk":
            continue
        decl = f"wire [{width - 1}:0] {name}"
        (inputs if incoming else wires).append(decl)
        if name in ("nl_axi_awvalid", "nl_axi_wvalid", "nl_wrsp_valid"):
            conns.append(f".{name}(1'b0)")
        else:
            conns.append(f".{name}({name})")

    if not multi:
        body = """
reg started = 0;
reg net_active = 0;
reg net_first = 1;
reg [3:0] net_left = 0;
reg seen_first = 0;
reg first_was_tf = 0;
reg saw_late_tf = 0;
reg saw_late_ok = 0;

wire rreq_fire = nl_rreq_valid && nl_rreq_ready;
wire rrsp_fire = nl_rrsp_valid && nl_rrsp_ready;
wire r_fire = nl_axi_rvalid && nl_axi_rready;

always @(posedge nl_clk) begin
  started <= 1'b1;
  if (nl_reset_n) begin
    if (rreq_fire) begin
      net_active <= 1'b1;
      net_first <= 1'b1;
      net_left <= nl_rreq_length;
    end
    if (rrsp_fire) begin
      if (net_left == 4'd0) begin
        net_active <= 1'b0;
        net_first <= 1'b1;
      end else begin
        net_first <= 1'b0;
        net_left <= net_left - 4'd1;
      end
      if (!nl_rrsp_first && nl_rrsp_result == 3'd4 && !nl_rrsp_error)
        saw_late_tf <= 1'b1;
      if (!nl_rrsp_first && nl_rrsp_result == 3'd0 && !nl_rrsp_error && nl_rrsp_data != 32'd0)
        saw_late_ok <= 1'b1;
    end
    if (r_fire) begin
      if (!seen_first) begin
        if (!nl_axi_rlast) begin
          seen_first <= 1'b1;
          first_was_tf <= (nl_axi_rresp == 3'b101);
        end
      end else if (nl_axi_rlast) begin
        seen_first <= 1'b0;
        first_was_tf <= 1'b0;
        saw_late_tf <= 1'b0;
        saw_late_ok <= 1'b0;
      end
    end
  end
end

always @* begin
  assume(nl_reset_n == started);
  // Well-formed network read response framing matching an issued read request.
  assume(!nl_rrsp_valid || net_active);
  assume(nl_rrsp_first == net_first);
  assume(nl_rrsp_last == (net_left == 4'd0));
  assume(nl_rrsp_result <= 3'd4);
  if (nl_reset_n && nl_axi_rvalid && seen_first) begin
    if (!first_was_tf)
      assert(nl_axi_rresp != 3'b101);
    else begin
      assert(nl_axi_rresp == 3'b101);
      assert(nl_axi_rdata == 32'd0);
    end
  end
end

always @(posedge nl_clk) if (nl_reset_n) begin
  cover(r_fire && seen_first && !first_was_tf && saw_late_tf && nl_axi_rresp == 3'b010);
  cover(r_fire && seen_first && first_was_tf && saw_late_ok &&
        nl_axi_rresp == 3'b101 && nl_axi_rdata == 32'd0);
end
"""
    else:
        body = """
reg started = 0;
reg [1:0] net_active = 2'b00;
reg [1:0] net_first = 2'b11;
reg [3:0] net_left [0:1];
reg [1:0] net_id [0:1];
reg older_tag = 1'b0;
reg [3:0] seen_first = 4'b0000;
reg [3:0] first_was_tf = 4'b0000;
reg [1:0] saw_late_tf = 2'b00;
reg [1:0] saw_late_ok = 2'b00;

initial begin
  net_left[0] = 4'd0; net_left[1] = 4'd0;
  net_id[0] = 2'd0;   net_id[1] = 2'd0;
end

wire rreq_fire = nl_rreq_valid && nl_rreq_ready;
wire rrsp_fire = nl_rrsp_valid && nl_rrsp_ready;
wire r_fire = nl_axi_rvalid && nl_axi_rready;

always @(posedge nl_clk) begin
  started <= 1'b1;
  if (nl_reset_n) begin
    if (rreq_fire) begin
      net_active[nl_rreq_tag] <= 1'b1;
      net_first[nl_rreq_tag] <= 1'b1;
      net_left[nl_rreq_tag] <= nl_rreq_length;
      net_id[nl_rreq_tag] <= nl_rreq_id;
      if (!net_active[~nl_rreq_tag])
        older_tag <= nl_rreq_tag;
      else
        older_tag <= ~nl_rreq_tag;
    end
    if (rrsp_fire) begin
      if (net_left[nl_rrsp_tag] == 4'd0) begin
        net_active[nl_rrsp_tag] <= 1'b0;
        net_first[nl_rrsp_tag] <= 1'b1;
        if (net_active[~nl_rrsp_tag])
          older_tag <= ~nl_rrsp_tag;
      end else begin
        net_first[nl_rrsp_tag] <= 1'b0;
        net_left[nl_rrsp_tag] <= net_left[nl_rrsp_tag] - 4'd1;
      end
      if (!nl_rrsp_first && nl_rrsp_result == 3'd4 && !nl_rrsp_error)
        saw_late_tf[nl_rrsp_tag] <= 1'b1;
      if (!nl_rrsp_first && nl_rrsp_result == 3'd0 && !nl_rrsp_error && nl_rrsp_data != 32'd0)
        saw_late_ok[nl_rrsp_tag] <= 1'b1;
    end
    if (r_fire) begin
      if (!seen_first[nl_axi_rid]) begin
        if (!nl_axi_rlast) begin
          seen_first[nl_axi_rid] <= 1'b1;
          first_was_tf[nl_axi_rid] <= (nl_axi_rresp == 3'b101);
        end
      end else if (nl_axi_rlast) begin
        seen_first[nl_axi_rid] <= 1'b0;
        first_was_tf[nl_axi_rid] <= 1'b0;
      end
    end
  end
end

always @* begin
  assume(nl_reset_n == started);
  // Well-formed per-slot read response framing matching issued requests (AXI A5.3.1: same-ID
  // responses return in issue order; different IDs may interleave freely).
  assume(!nl_rrsp_valid || net_active[nl_rrsp_tag]);
  assume(!nl_rrsp_valid || nl_rrsp_id == net_id[nl_rrsp_tag]);
  assume(!nl_rrsp_valid || nl_rrsp_first == net_first[nl_rrsp_tag]);
  assume(!nl_rrsp_valid || nl_rrsp_last == (net_left[nl_rrsp_tag] == 4'd0));
  if (nl_rrsp_valid && net_active[0] && net_active[1] && net_id[0] == net_id[1])
    assume(nl_rrsp_tag == older_tag);
  assume(nl_rrsp_result <= 3'd4);
  if (nl_reset_n && nl_axi_rvalid && seen_first[nl_axi_rid]) begin
    if (!first_was_tf[nl_axi_rid])
      assert(nl_axi_rresp != 3'b101);
    else begin
      assert(nl_axi_rresp == 3'b101);
      assert(nl_axi_rdata == 32'd0);
    end
  end
end

always @(posedge nl_clk) if (nl_reset_n) begin
  cover(r_fire && seen_first[nl_axi_rid] && !first_was_tf[nl_axi_rid] &&
        (|saw_late_tf) && nl_axi_rresp == 3'b010);
  cover(r_fire && seen_first[nl_axi_rid] && first_was_tf[nl_axi_rid] &&
        (|saw_late_ok) && nl_axi_rresp == 3'b101 && nl_axi_rdata == 32'd0);
  cover(seen_first[0] && seen_first[1] && first_was_tf[0] && !first_was_tf[1]);
end
"""

    return f"""module formal_top(input wire nl_clk, {', '.join('input ' + s for s in inputs)});
{';'.join(wires)};
{module} dut(.nl_clk(nl_clk), {','.join(conns)});
{body}
endmodule
"""


def run_case(fixture, base_work, kind):
    work = Path(tempfile.mkdtemp(prefix=f"{kind}-", dir=base_work)).resolve()
    mode = "resp3_multi" if kind == "multi" else "resp3"
    subprocess.run([str(fixture.resolve()), str(work), f"init_{kind}", "32", "4", "2", mode],
                   check=True, timeout=60)
    ports = [(n, int(w), int(i)) for n, w, i in
             (line.split() for line in (work / "ports.tsv").read_text().splitlines())]
    module = re.search(r"module\s+(\w+)", (work / "network.v").read_text())[1]
    (work / "formal_top.sv").write_text(build_harness(ports, module, kind == "multi"))
    sby = """[tasks]
prove
cover
[options]
prove: mode prove
prove: depth 20
prove: timeout 300
prove: aigsmt z3
cover: mode cover
cover: depth 24
cover: timeout 120
[engines]
prove: abc pdr
cover: smtbmc z3
[script]
read_verilog -formal network.v
read_verilog -formal -sv formal_top.sv
prep -top formal_top
[files]
network.v
formal_top.sv
"""
    (work / "transfault.sby").write_text(sby)
    with subprocess.Popen(["sby", "transfault.sby"], cwd=work, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, start_new_session=True) as proc:
        try:
            out, err = proc.communicate(timeout=360)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            out, err = proc.communicate()
            print(out, err)
            print("TIMEOUT", kind, work)
            return 1
        code = proc.returncode
    for task in ("prove", "cover"):
        status = work / f"transfault_{task}" / "status"
        if not status.exists() or status.read_text().split()[0] != "PASS":
            print(out, err)
            print("FAIL", kind, task, work)
            return 1
    print(f"AXI5_TRANSFAULT_FORMAL {kind} prove=PASS cover=PASS")
    return code


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--fixture", type=Path, required=True)
    ap.add_argument("--work", type=Path, required=True)
    ap.add_argument("--case", choices=("single", "multi", "all"), default="all")
    args = ap.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    cases = ("single", "multi") if args.case == "all" else (args.case,)
    for kind in cases:
        rc = run_case(args.fixture, args.work, kind)
        if rc:
            return rc
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
