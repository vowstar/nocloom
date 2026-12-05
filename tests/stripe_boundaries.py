"""Compare source and target transfers with byte-addressed stripe and ordinary windows."""
from collections import Counter, defaultdict
import json
from pathlib import Path
import subprocess
import sys
import tempfile

from sim_engine import Simulation, generated_rtl
from stripe_bench import axi4_target_bfm, axi_initiator_helpers, port_decls_and_conns


# Base, size, grain, member count and ordinary windows. Run each layout with both
# automatic and named routing. An aligned single-slot design also answers misses locally.
SHAPES = (
    (0x80001080, 0x1000, 64, 2, ("far_other", "same_page_other")),
    (0x80000080, 0x2100, 64, 2, ("far_member", "same_page_member")),
    (0x80001000, 0x1100, 64, 2, ("none", "next_page_other")),
    (0x80000000, 0x1400, 256, 4, ("none", "next_page_member")),
    (0x80000fc0, 0x0180, 16, 4, ("same_page_member", "same_page_other")),
    (0x80000800, 0x0400, 32, 2, ("after_member", "after_other")),
    (0x80001000, 0x2000, 64, 4, ("none", "next_page_other")),
)


def ordinary_window(base, size, layout, members):
    if layout == "none":
        return None
    member = 0 if layout.endswith("member") else members
    if layout == "far_member":
        return 0x10000000, 0x4000, member, 0x100000
    if layout == "far_other":
        return 0x4000, 4096, member, 0
    if layout.startswith("after_"):
        return base + size + 128, 64, member, 0x4000
    if layout.startswith("next_page"):
        return (base + size + 4095) & ~4095, 4096, member, 0x4000
    # A gap separates the ordinary window from the stripe, within its first page.
    return (base & ~4095), 64, member, 0x4000


def definition(base, size, grain, members, ordinary, default):
    def port(name):
        return dict(name=name, protocol="axi4", clock_domain="main", data_width=64,
                    address_width=32, id_width=4, len_width=8)

    source = dict(port("cpu"), max_outstanding=1 if default in ("single", "local") else 4)
    targets = [dict(port(f"m{i}"), attributes="amba", id_width=8,
                    address_width=33 - members.bit_length())
               for i in range(members + (1 if ordinary and ordinary[2] == members else 0))]
    if ordinary:
        at, length, member, local = ordinary
        targets[member]["mappings"] = [dict(base=hex(at), size=hex(length), local_address=hex(local))]
    if default == "named":
        source["default_target"] = targets[ordinary[2] if ordinary else 0]["name"]
    stripe = dict(name="dram", base=hex(base), size=hex(size), stripe_bytes=grain,
                  members=[dict(target=f"m{i}", local_address=hex(i * 4096)) for i in range(members)])
    return dict(schema_version=10, name="boundaries", address_width=32, reset_ports=[dict(name="aresetn")],
                clock_domains=[dict(name="main", clock_port="aclk", reset_port="aresetn", gated=False)],
                initiators=[source], targets=targets, address_stripes=[stripe], connectivity="all",
                output=dict(backend="verilog", language="verilog_2001"))


def decode(address, base, size, grain, members, ordinary):
    if base <= address < base + size:
        stripe, lane = divmod(address - base, grain)
        row, member = divmod(stripe, members)
        return member, member * 4096 + row * grain + lane
    if ordinary:
        at, length, member, local = ordinary
        if at <= address < at + length:
            return member, local + address - at
    return None


def transactions(base, size, grain, members, ordinary):
    edges = {base, base + size}
    edges.update(range((base + 4095) & ~4095, base + size, 4096))
    edges.update(base + i * grain for i in range(1, members + 1))
    if ordinary:
        edges.update((ordinary[0], ordinary[0] + ordinary[1]))
    for start in sorted({edge + offset for edge in edges for offset in (-24, -16, -8, 0, 8)}):
        for count in (1, 2, 4, 8, 16):
            for burst in (1, 2):
                if burst == 2 and count == 1:
                    continue
                span = count * 8
                lo = start if burst == 1 else start // span * span
                if lo // 4096 != (lo + span - 1) // 4096:
                    continue
                addresses = [start + 8 * k if burst == 1 else lo + (start - lo + 8 * k) % span
                             for k in range(count)]
                yield start, count, burst, addresses


def word(member, local):
    return sum(((a ^ (a >> 8) ^ (61 * member + 83)) & 255) << (8 * k)
               for k, a in enumerate(range(local, local + 8)))


def payload(tx, beat):
    return ((0xf3a52d19 ^ tx) << 32) | (0x1d5ba973 ^ (tx * 257 + beat))


def exercise(cli, work, shape, layout, default):
    base, size, grain, members, _ = shape
    ordinary = ordinary_window(base, size, layout, members)
    cfg = definition(base, size, grain, members, ordinary, default)
    work.mkdir()
    path = work / "design.yaml"
    path.write_text(json.dumps(cfg))
    out = work / "out"
    subprocess.run([cli, "generate", path, "--out-dir", out], check=True)
    rtl = out / "nocloom_boundaries.v"
    (work / "network.v").write_text(generated_rtl(rtl))
    report = json.loads(next(out.glob("*.map.json")).read_text())["definition"]
    assert ("cpu" in report.get("local_decode_misses", [])) == (default == "local"), report.keys()
    decl, connect = port_decls_and_conns(rtl, "nocloom_boundaries")
    helpers = axi_initiator_helpers("cpu", "aclk", 64, 4, 8, 0, 1, "1234")
    models, monitors, initial = [], [], []
    for i, target in enumerate(cfg["targets"]):
        low = i * 4096 if i < members else ordinary[3]
        high = low + size // members if i < members else low
        if ordinary and i == ordinary[2]:
            high = max(high, ordinary[3] + ordinary[1])
        name = target["name"]
        models.append(axi4_target_bfm(name, i, "aclk", "aresetn", 64, target["address_width"],
                                      8, 8, low, high - low, 1 << 30, 2, "ACE1"))
        initial.append(f"for (j=0; j<{high - low}; j=j+1) {name}_mem[j] = "
                       f"(j+{low}) ^ ((j+{low}) >> 8) ^ {61*i+83};")
        monitors.append(f"""
always @(posedge aclk) begin
  if (nl_t_{name}_wvalid && nl_t_{name}_wready)
    $fdisplay(trace, "W %0d {i} %h %h %h", tx, {name}_w_addr, nl_t_{name}_wstrb, nl_t_{name}_wdata);
  if (nl_t_{name}_rvalid && nl_t_{name}_rready)
    $fdisplay(trace, "R %0d {i} %h", tx, {name}_r_addr);
end""")
    (work / "tb.sv").write_text(f"""`timescale 1ns/1ps
module tb;
{decl}
nocloom_boundaries dut({connect});
initial aclk=0;
always #5 aclk=~aclk;
reg [7:0] ref_mem[0:0];
reg ref_written[0:0];
integer j, k, tx, vectors, trace, count, burst, wr, resp, rc;
reg [31:0] addr;
{chr(10).join(models)}
{helpers}
{chr(10).join(monitors)}
initial begin
  trace=$fopen("trace.txt","w");
  vectors=$fopen("vectors.txt","r");
  aresetn=0;
  repeat(10) @(negedge aclk);
  {chr(10).join(initial)}
  aresetn=1;
  repeat(10) @(negedge aclk);
  while (!$feof(vectors)) begin
    rc=$fscanf(vectors, "%d %h %d %d %d %d", tx, addr, count, burst, wr, resp);
    if (rc == 6) begin
      if (wr) begin
        for (k=0; k<count; k=k+1) begin
          cpu_sbuf[k]=8'hff;
          cpu_wbuf[k]={{32'hf3a52d19 ^ tx, 32'h1d5ba973 ^ (tx * 32'd257 + k)}};
        end
        write_cpu(addr, count-1, 3, burst, 0, 0, resp, 0);
        $fdisplay(trace, "B %0d %0d", tx, cpu_bresp);
      end else begin
        read_check_cpu(addr, count-1, 3, burst, 0, 0, 3, 0);
        for (k=0; k<count; k=k+1)
          $fdisplay(trace, "S %0d %0d %h %h", tx, k, cpu_rresp[k], cpu_rbuf[k]);
      end
    end
  end
  $fclose(trace);
  $display("CHECK_PASS");
  $finish;
end
initial begin #100000000; $fatal(1, "transaction timeout"); end
endmodule
""")
    commands, ordered, expected, memory = [], [], defaultdict(list), {}
    beats = 0
    for start, count, burst, addresses in transactions(base, size, grain, members, ordinary):
        mapped = [decode(a, base, size, grain, members, ordinary) for a in addresses]
        for wr in (0, 1, 0):
            tx = len(commands)
            ordered.append(burst == 1)
            resp = 3 if None in mapped else 0
            commands.append(f"{tx} {start:x} {count} {burst} {wr} {resp}")
            if wr:
                expected["B", tx].append((resp,))
            for k, loc in enumerate(mapped):
                if not wr:
                    value = memory.get(loc, word(*loc)) if loc else 0
                    expected["S", tx].append((k, 0 if loc else 3, value))
                if loc:
                    if wr:
                        memory[loc] = payload(tx, k)
                        expected["W", tx].append((*loc, 255, memory[loc]))
                    else:
                        expected["R", tx].append(loc)
            beats += count
    (work / "vectors.txt").write_text("\n".join(commands) + "\n")
    result = Simulation(work, "network.v", run_timeout=150).run()
    assert result.returncode == 0, (work, result.stdout[-2000:])
    actual = defaultdict(list)
    for line in (work / "trace.txt").read_text().splitlines():
        tag, number, *values = line.split()
        # Target number and source beat index are decimal. Addresses, strobes and data are hex.
        actual[tag, int(number)].append(tuple(int(v, 10 if k == 0 else 16) for k, v in enumerate(values)))
    for key in sorted(expected.keys() | actual.keys()):
        a, b = actual[key], expected[key]
        assert (a == b if ordered[key[1]] or key[0] in ("S", "B") else Counter(a) == Counter(b)), (
            work.name, commands[key[1]], key, a, b)
    print(f"{work.name}: {len(commands)} bursts, {beats} beats", flush=True)
    return len(commands), beats


def main():
    cli, index = sys.argv[1:]
    shape = SHAPES[int(index)]
    parent = Path(tempfile.mkdtemp(dir=Path.cwd()))
    runs = [(layout, mode) for layout in shape[-1] for mode in ("auto", "named")]
    if int(index) == 3:
        runs.append(("none", "single"))
    if int(index) == len(SHAPES) - 1:
        runs.append(("none", "local"))
    results = [exercise(cli, parent / f"{layout}_{mode}", shape, layout, mode) for layout, mode in runs]
    print(f"shape {index}: {len(results)} designs, {sum(r[0] for r in results)} bursts, "
          f"{sum(r[1] for r in results)} beats")


if __name__ == "__main__":
    main()
