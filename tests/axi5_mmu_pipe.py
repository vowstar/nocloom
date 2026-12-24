"""AxMMUVALID through the port pipes of AXI5 and ACE5-Lite initiators and targets.

An initiator sends reads and writes back to back. Each request has its own address, stream ID
and kind: a physical request to the memory, an untranslated request whose address is also in the
window of the memory, or a physical request to the translation target. Neighbouring requests
have different kinds, and AxMMUVALID changes as soon as a request is accepted. The targets stall,
so requests wait in the pipes. Behind a backward pipe a request waits in the slot only while the
initiator cannot start it, so the initiator has one or two bursts in flight.

Every request has to reach the target of its kind once, with its own AxMMUVALID and stream ID
and, on a port with parity, with the AxMMUCHK of these values. A stalled target port has to hold
AxMMUVALID. The same holds at a target that gives AxMMUVALID to the requests of two initiators
without this signal.
"""
import argparse
import tempfile
from pathlib import Path

from ace5_opcode_bench import generate_network, run_sim, sv_decls
from axi5_mmu_bench import _mmu_check_plan, _parity_expr

PASS = "CHECK_PASS AXI5 MMU PIPE"
# Protocol, version of the MMU signals, slice of the target ports, interface parity, and bursts in
# flight.
FACES = (("axi5", "v3", "forward", True, 1), ("axi5", "v4", "full", True, 2),
         ("ace5_lite", "v3", "full", True, 1), ("ace5_lite", "v4", "forward", False, 2))
SLICES = ("backward", "forward", "full")


def network(protocol, version, source, target, check, bursts):
    mmu = dict(untranslated=version, sid_width=16, ssid_width=8, mmu_flow=True)
    if check:
        mmu["interface_check"] = "all"
    port = dict(clock_domain="main", data_width=64, len_width=8, max_outstanding=8)
    return dict(
        schema_version=10, name="mmu_pipe", address_width=32, clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n")],
        initiators=[dict(port, name="dma", protocol=protocol, id_width=2, axi5=mmu,
                         max_outstanding=bursts, translation_target="smmu",
                         pipes=dict(request=dict(slice=source)))],
        targets=[
            dict(port, name="mem", protocol="axi4", id_width=6, attributes='amba',
                 mappings=[dict(base="0x0", size="0x10000", local_address="0x0")]),
            dict(port, name="smmu", protocol=protocol, id_width=6, attributes='amba', axi5=mmu,
                 pipes=dict(request=dict(slice=target)),
                 mappings=[dict(base="0x10000", size="0x10000", local_address="0x10000")])],
        transport=dict(data_width=64), connectivity="all",
        output=dict(backend="verilog", language="verilog_2001"))


SHARED = """
localparam COUNT = 400;
function automatic [31:0] address(input [1:0] kind, input integer n);
  address = (kind == 2 ? 32'h10000 : 32'h0) + 8 * n;
endfunction
function automatic [15:0] stream(input integer n);
  stream = n * 16'd40503;
endfunction
"""

# One channel of requests: AX stands for ar or aw. Kind 0 is physical to mem, 1 untranslated and
# 2 physical to smmu.
REQUESTS = """
reg [1:0] AX_kind [0:COUNT-1], AX_id [0:COUNT-1];
reg [1:0] AX_seen [0:COUNT-1];
reg AX_done [0:COUNT-1];
integer AX_sent, AX_back, AX_arrived, AX_stall, AX_changed, AX_seed;
initial begin : AX_requests
  integer n, k;
  AX_sent = 0; AX_back = 0; AX_arrived = 0; AX_stall = 0; AX_changed = 0; AX_seed = SEED;
  for (n = 0; n < COUNT; n = n + 1) begin
    AX_seen[n] = 0; AX_done[n] = 0; AX_id[n] = $random(AX_seed);
    AX_kind[n] = {$random(AX_seed)} % 3;
    // Most neighbours differ in AxMMUVALID.
    if (n > 0 && ($random(AX_seed) & 3) != 0) AX_kind[n] = AX_kind[n - 1] == 1 ? 2 * (n & 1) : 1;
  end
  wait (started);
  for (n = 0; n < COUNT; n = n + 1) begin
    @(negedge clk_main);
    for (k = 0; ($random(AX_seed) & 7) == 0; k = k + 1) @(negedge clk_main);
    I_AXvalid = 1; I_AXaddr = address(AX_kind[n], n); I_AXid = AX_id[n];
    I_AXlen = 0; I_AXsize = 3; I_AXburst = 1;
    I_AXmmuvalid = AX_kind[n] == 1; I_AXmmusid = stream(n); I_AXmmusecsid = n;
    I_AXmmussidv = n >> 1; I_AXmmussid = n + 7; I_AXmmuflow = n >> 2;
    @(posedge clk_main);
    while (!I_AXready) begin AX_stall = AX_stall + 1; @(posedge clk_main); end
    AX_sent = n + 1;
    // The port is idle until the next request, with the other value of AxMMUVALID.
    #1 I_AXvalid = 0; I_AXmmuvalid = !I_AXmmuvalid;
    if (n + 1 < COUNT && (AX_kind[n] == 1) != (AX_kind[n + 1] == 1)) AX_changed = AX_changed + 1;
  end
end
reg AX_waits, AX_held;
always @(posedge clk_main) if (started) begin : AX_arrivals
  integer n;
  if (nl_t_mem_AXvalid && nl_t_mem_AXready) begin
    n = nl_t_mem_AXaddr[12:3];
    if (n >= AX_sent || AX_seen[n] || AX_kind[n] != 0 || nl_t_mem_AXaddr != address(0, n)) begin
      $display("CHECK_FAIL AX request %0d of kind %0d at the memory, address %h", n, AX_kind[n],
               nl_t_mem_AXaddr); $fatal(1);
    end
    AX_seen[n] = 1; AX_arrived = AX_arrived + 1;
  end
  if (nl_t_smmu_AXvalid && nl_t_smmu_AXready) begin
    n = nl_t_smmu_AXaddr[12:3];
    if (n >= AX_sent || AX_seen[n] || AX_kind[n] == 0 ||
        nl_t_smmu_AXaddr != address(AX_kind[n], n)) begin
      $display("CHECK_FAIL AX request %0d of kind %0d at the translation target, address %h", n,
               AX_kind[n], nl_t_smmu_AXaddr); $fatal(1);
    end
    if (nl_t_smmu_AXmmuvalid !== (AX_kind[n] == 1) || nl_t_smmu_AXmmusid !== stream(n)) begin
      $display("CHECK_FAIL AX request %0d of kind %0d has AxMMUVALID %b and stream %h", n,
               AX_kind[n], nl_t_smmu_AXmmuvalid, nl_t_smmu_AXmmusid); $fatal(1);
    end
    AX_PARITY
    AX_seen[n] = 1; AX_arrived = AX_arrived + 1;
  end
  if (AX_waits && nl_t_smmu_AXmmuvalid !== AX_held) begin
    $display("CHECK_FAIL AX AxMMUVALID changes at a stalled target port"); $fatal(1);
  end
  AX_waits = nl_t_smmu_AXvalid && !nl_t_smmu_AXready; AX_held = nl_t_smmu_AXmmuvalid;
end else AX_waits = 0;
"""
PARITY = """if (nl_t_smmu_AXmmuchk !== ~^{AX_kind[n] == 2'd1, n[0], n[1], n[3:2]}) begin
      $display("CHECK_FAIL AX request %0d has the wrong AxMMUCHK", n); $fatal(1);
    end"""

BENCH = """
initial begin : write_data
  integer n;
  wait (started);
  for (n = 0; n < COUNT; n = n + 1) begin
    @(negedge clk_main);
    I_wvalid = 1; I_wdata = n; I_wstrb = 8'hff; I_wlast = 1;
    @(posedge clk_main); while (!I_wready) @(posedge clk_main);
  end
  @(negedge clk_main) I_wvalid = 0;
end
integer seed;
always @(negedge clk_main) if (started) begin
  I_rready = ($random(seed) & 3) != 0; I_bready = ($random(seed) & 3) != 0;
end
always @(posedge clk_main) if (started) begin : responses
  integer n;
  if (I_rvalid && I_rready) begin
    n = 0;
    while (n < ar_sent && (ar_done[n] || ar_id[n] != I_rid)) n = n + 1;
    if (n >= ar_sent || I_rresp !== 0 || !I_rlast || I_rdata !== {32'h5a, address(ar_kind[n], n)})
      begin $display("CHECK_FAIL read %0d resp %0d data %h", n, I_rresp, I_rdata); $fatal(1); end
    ar_done[n] = 1; ar_back = ar_back + 1;
  end
  if (I_bvalid && I_bready) begin
    n = 0;
    while (n < aw_sent && (aw_done[n] || aw_id[n] != I_bid)) n = n + 1;
    if (n >= aw_sent || I_bresp !== 0) begin
      $display("CHECK_FAIL write %0d resp %0d", n, I_bresp); $fatal(1);
    end
    aw_done[n] = 1; aw_back = aw_back + 1;
  end
end
initial begin : main
  integer cycle;
  INIT_INPUTS
  started = 0; reset_n = 0; seed = 5;
  repeat (5) @(negedge clk_main);
  reset_n = 1;
  repeat (10) @(negedge clk_main);
  started = 1;
  for (cycle = 0; cycle < 40000 && (ar_back < COUNT || aw_back < COUNT); cycle = cycle + 1)
    @(posedge clk_main);
  if (ar_back != COUNT || aw_back != COUNT || ar_arrived != COUNT || aw_arrived != COUNT) begin
    $display("CHECK_FAIL reads %0d writes %0d", ar_back, aw_back); $fatal(1);
  end
  if (ar_stall < 100 || aw_stall < 100 || ar_changed < 200 || aw_changed < 200) begin
    $display("CHECK_FAIL coverage stalls %0d %0d changes %0d %0d", ar_stall, aw_stall, ar_changed,
             aw_changed); $fatal(1);
  end
  $display("CHECK_PASS AXI5 MMU PIPE stalls %0d %0d changes %0d %0d", ar_stall, aw_stall,
           ar_changed, aw_changed);
  $finish;
end
"""

# A target that queues requests, answers in order and stalls in long runs.
RESPONDER = """
module responder #(parameter SEED = 1) (
  input wire clk, rst_n,
  input wire arvalid, output reg arready, input wire [31:0] araddr, input wire [5:0] arid,
  output reg rvalid, input wire rready, output reg [63:0] rdata, output reg rlast,
  output reg [5:0] rid,
  input wire awvalid, output reg awready, input wire [5:0] awid,
  input wire wvalid, output reg wready, input wire wlast,
  output reg bvalid, input wire bready, output reg [5:0] bid);
reg [31:0] ra [0:7];
reg [5:0] ri [0:7], wi [0:7];
integer rin, rout, win, wout, bout, seed, cycle;
wire open = (cycle % 24) > 11;
always @(posedge clk)
  if (!rst_n) begin
    arready <= 0; rvalid <= 0; rlast <= 0; rdata <= 0; rid <= 0;
    awready <= 0; wready <= 0; bvalid <= 0; bid <= 0;
    rin = 0; rout = 0; win = 0; wout = 0; bout = 0; seed = SEED; cycle = 0;
  end else begin
    cycle = cycle + 1;
    if (arvalid && arready) begin ra[rin % 8] = araddr; ri[rin % 8] = arid; rin = rin + 1; end
    if (awvalid && awready) begin wi[win % 8] = awid; win = win + 1; end
    if (wvalid && wready && wlast) wout = wout + 1;
    arready <= open && rin - rout < 7 && ($random(seed) & 1);
    awready <= open && win - bout < 7 && ($random(seed) & 1);
    wready <= win > wout;
    if (!rvalid || rready) begin
      rvalid <= rin != rout;
      if (rin != rout) begin
        rdata <= {32'h5a, ra[rout % 8]}; rid <= ri[rout % 8]; rlast <= 1; rout = rout + 1;
      end
    end
    if (!bvalid || bready) begin
      bvalid <= bout != wout;
      if (bout != wout) begin bid <= wi[bout % 8]; bout = bout + 1; end
    end
  end
endmodule
"""
RESPONSES = ("arready", "rvalid", "rdata", "rlast", "rid", "awready", "wready", "bvalid", "bid")
OBSERVED = ("arvalid", "araddr", "arid", "rready", "awvalid", "awid", "wvalid", "wlast", "bready")


def bench(ports, check):
    derived, monitors = {}, []
    if check:
        stems = ("nl_i_dma_", "nl_t_smmu_")
        _, groups = _mmu_check_plan(ports, stems)
        inputs = {p["name"] for p in ports if p["direction"] == "input"}
        for name, (chunks, _, stem, channel, control, odd) in groups.items():
            if name in inputs:
                derived[name] = _parity_expr(chunks, odd)
            else:
                active = "1" if control else f"{stem}{channel}valid"
                monitors.append((f"{active} && {name} !== {_parity_expr(chunks, odd)}", name))
        monitors += [(f"{stem}check_error !== 0", f"{stem}check_error") for stem in stems]
    body = "".join(REQUESTS.replace("AX_PARITY", PARITY if check else "").replace("AX", channel)
                   .replace("SEED", seed) for channel, seed in (("ar", "11"), ("aw", "23")))
    watch = "\n".join(f'  if ({bad}) begin $display("CHECK_FAIL {name}"); $fatal(1); end'
                      for bad, name in monitors)
    return testbench(ports, derived, lambda inits: (
        SHARED + body + BENCH.replace("INIT_INPUTS", inits)).replace("I_", "nl_i_dma_") +
        f"\nalways @(posedge clk_main) if (started) begin\n{watch}\nend\n")


# The network with a responder at each target, and the body that drives it.
def testbench(ports, derived, body):
    driven = {f"nl_t_{t}_{s}" for t in ("mem", "smmu") for s in RESPONSES}
    own = [dict(p, direction="output") if p["name"] in driven else p for p in ports]
    decls, inits, conn = sv_decls(own, derived=derived)
    targets = "\n".join(
        f"responder #(.SEED({seed})) r_{t}(.clk(clk_main), .rst_n(reset_n), " +
        ", ".join(f".{s}(nl_t_{t}_{s})" for s in (*RESPONSES, *OBSERVED)) + ");"
        for t, seed in (("mem", 101), ("smmu", 103)))
    return f"""{RESPONDER}
module tb;
reg clk_main = 0;
reg started = 0;
always #5 clk_main = ~clk_main;
{decls}
nocloom_mmu_pipe dut({conn});
{targets}
{body(inits)}
endmodule
"""


# Two sources without AxMMUVALID share a target with it: every request of dma is untranslated,
# every request of cpu is physical.
def shared_network(version, source):
    d = network("axi5", version, source, "full", False, 4)
    dma = d["initiators"][0]
    dma["axi5"] = dict(dma["axi5"], untranslated="v2")
    cpu = {k: v for k, v in dma.items() if k not in ("axi5", "translation_target")}
    d["initiators"].append(dict(cpu, name="cpu"))
    return d


SHARED_REQUESTS = """
initial begin : I_AX_requests
  integer n, seed;
  seed = SEED;
  wait (started);
  for (n = 0; n < COUNT; n = n + 1) begin
    @(negedge clk_main);
    while (($random(seed) & 7) == 0) @(negedge clk_main);
    I_AXvalid = 1; I_AXaddr = address(KIND, n); I_AXid = $random(seed);
    I_AXlen = 0; I_AXsize = 3; I_AXburst = 1;
    @(posedge clk_main);
    while (!I_AXready) @(posedge clk_main);
    #1 I_AXvalid = 0;
  end
end
"""
SHARED_ARRIVALS = """
integer AX_untranslated = 0, AX_physical = 0, AX_changed = 0;
reg AX_waits = 0, AX_held = 0, AX_last = 0;
always @(posedge clk_main) if (started) begin
  if (AX_waits && nl_t_smmu_AXmmuvalid !== AX_held) begin
    $display("CHECK_FAIL AX AxMMUVALID changes at a stalled target port"); $fatal(1);
  end
  AX_waits = nl_t_smmu_AXvalid && !nl_t_smmu_AXready; AX_held = nl_t_smmu_AXmmuvalid;
  if (nl_t_smmu_AXvalid && nl_t_smmu_AXready) begin
    if (nl_t_smmu_AXmmuvalid !== !nl_t_smmu_AXaddr[16]) begin
      $display("CHECK_FAIL AX address %h has AxMMUVALID %b", nl_t_smmu_AXaddr,
               nl_t_smmu_AXmmuvalid); $fatal(1);
    end
    if (nl_t_smmu_AXaddr[16]) AX_physical = AX_physical + 1;
    else AX_untranslated = AX_untranslated + 1;
    if (nl_t_smmu_AXmmuvalid !== AX_last) AX_changed = AX_changed + 1;
    AX_last = nl_t_smmu_AXmmuvalid;
  end
end
"""
SHARED_BENCH = """
initial begin : main
  integer cycle;
  INIT_INPUTS
  started = 0; reset_n = 0;
  repeat (5) @(negedge clk_main);
  reset_n = 1;
  nl_i_dma_rready = 1; nl_i_dma_bready = 1; nl_i_cpu_rready = 1; nl_i_cpu_bready = 1;
  nl_i_dma_wvalid = 1; nl_i_dma_wlast = 1; nl_i_cpu_wvalid = 1; nl_i_cpu_wlast = 1;
  repeat (10) @(negedge clk_main);
  started = 1;
  for (cycle = 0; cycle < 40000 && (ar_untranslated < COUNT || ar_physical < COUNT ||
       aw_untranslated < COUNT || aw_physical < COUNT); cycle = cycle + 1) @(posedge clk_main);
  if (ar_untranslated != COUNT || ar_physical != COUNT || aw_untranslated != COUNT ||
      aw_physical != COUNT || ar_changed < 100 || aw_changed < 100) begin
    $display("CHECK_FAIL reads %0d %0d writes %0d %0d changes %0d %0d", ar_untranslated,
             ar_physical, aw_untranslated, aw_physical, ar_changed, aw_changed); $fatal(1);
  end
  $display("CHECK_PASS AXI5 MMU PIPE shared target changes %0d %0d", ar_changed, aw_changed);
  $finish;
end
"""


def shared_bench(ports):
    body = "".join(
        SHARED_REQUESTS.replace("I_AX_requests", f"{source}_{channel}_requests")
        .replace("I_", f"nl_i_{source}_").replace("AX", channel).replace("KIND", str(kind)).replace("SEED", str(seed))
        for source, kind in (("dma", 1), ("cpu", 2))
        for channel, seed in (("ar", 31 + kind), ("aw", 41 + kind)))
    body += "".join(SHARED_ARRIVALS.replace("AX", channel) for channel in ("ar", "aw"))
    return testbench(ports, {}, lambda inits: SHARED + body +
                     SHARED_BENCH.replace("INIT_INPUTS", inits))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--slice", choices=SLICES, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(dir=args.work))
    failed = []
    for protocol, version, target, check, bursts in FACES:
        name = f"{protocol}_{version}_{target}"
        ports = generate_network(args.cli, work / name, "mmu_pipe",
                                 network(protocol, version, args.slice, target, check, bursts))
        if run_sim(work / name, work / name / "compile", bench(ports, check), PASS):
            failed.append(name)
    for version in ("v3", "v4"):
        name = f"shared_{version}"
        ports = generate_network(args.cli, work / name, "mmu_pipe",
                                 shared_network(version, args.slice))
        if run_sim(work / name, work / name / "compile", shared_bench(ports), PASS):
            failed.append(name)
    if failed:
        raise SystemExit(f"AxMMUVALID is wrong behind a {args.slice} pipe: {', '.join(failed)}")


if __name__ == "__main__":
    main()
