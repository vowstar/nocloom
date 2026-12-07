"""Observe one narrow WRAP read at a wide target with and without a packet limit."""
from pathlib import Path
import sys
import tempfile

from run_wide_words_rate import _run_cli_gen
from sim_engine import generated_rtl, Simulation


def run(cli, work, word, capped):
    targets = [dict(name=f"t{i}", clock_domain="main", protocol="axi4", data_width=8 * word,
                    id_width=5, len_width=8, max_outstanding=8, attributes="amba",
                    mappings=[dict(base=hex(i << 24), size="0x1000000")]) for i in range(2)]
    sources = [dict(name=f"i{i}", clock_domain="main", protocol="axi4", data_width=8 * word,
                    id_width=4, len_width=8, max_outstanding=8) for i in range(2)]
    transport = dict(transport_word_bytes=word)
    if capped:
        transport["packet_limits"] = [dict(source=s["name"], target="t0", max_bytes=word)
                                      for s in sources]
    cfg = dict(schema_version=10, name="wide_wrap", address_width=32, clock_gating=False,
               reset_ports=[dict(name="reset_n")],
               clock_domains=[dict(name="main", clock_port="clk", reset_port="reset_n", gated=False)],
               initiators=sources, targets=targets, transport=transport, connectivity="all",
               output=dict(backend="verilog", language="verilog_2001"))
    _, mapping, rtl = _run_cli_gen(cli, cfg, work)
    (work / "network.v").write_text(generated_rtl(rtl))
    drive = dict(nl_i_i0_araddr=word // 2, nl_i_i0_arlen=3,
                 nl_i_i0_arsize=(word // 2).bit_length() - 1, nl_i_i0_arburst=2,
                 nl_i_i0_arcache=3, nl_i_i0_rready=1, nl_t_t0_arready=1)
    signals = {"clk", "reset_n", "nl_i_i0_arvalid", "nl_i_i0_arready",
               "nl_t_t0_arvalid", "nl_t_t0_arburst", "nl_t_t0_arlen", "nl_t_t0_araddr"}
    decl, ports = [], []
    for port in mapping["ports"]:
        name, width = port["name"], port["width"]
        if name in signals:
            kind = "reg" if port["direction"] == "input" else "wire"
            decl.append(f"{kind} [{width - 1}:0] {name};")
            ports.append(f".{name}({name})")
        elif port["direction"] == "input":
            ports.append(f".{name}({width}'d{drive.get(name, 0)})")
    (work / "tb.sv").write_text(f"""
module tb;
{chr(10).join(decl)}
{mapping['module']} dut({', '.join(ports)});
initial clk = 0;
always #5 clk = ~clk;
always @(posedge clk)
  if (reset_n && nl_t_t0_arvalid)
    $display("TARGET_AR %0d %0d %0d", nl_t_t0_arburst, nl_t_t0_arlen, nl_t_t0_araddr);
initial begin
  reset_n = 0;
  nl_i_i0_arvalid = 0;
  repeat (8) @(negedge clk);
  reset_n = 1;
  repeat (8) @(negedge clk);
  nl_i_i0_arvalid = 1;
  @(posedge clk);
  while (!nl_i_i0_arready) @(posedge clk);
  @(negedge clk);
  nl_i_i0_arvalid = 0;
  repeat (100) @(negedge clk);
  $display("NOCLOOM_PASS");
  $finish;
end
initial begin #3000; $fatal(1, "AR timeout"); end
endmodule
""")
    result = Simulation(work, "network.v").run()
    assert result.returncode == 0, result.stdout
    seen = [tuple(map(int, line.split()[1:])) for line in result.stdout.splitlines()
            if line.startswith("TARGET_AR ")]
    expected = [(1, 0, addr) for addr in (word // 2, word, 0)] if capped else [(2, 1, 0)]
    print(word, capped, seen, flush=True)
    assert seen == expected, (seen, expected)


if __name__ == "__main__":
    cli, parent = sys.argv[1:]
    root = Path(tempfile.mkdtemp(dir=parent))
    for word in (64, 128):
        for capped in (False, True):
            run(cli, root / f"{word}_{int(capped)}", word, capped)
