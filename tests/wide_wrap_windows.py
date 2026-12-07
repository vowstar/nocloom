"""Run WRAP and INCR reads over nested windows and decode misses on 64-byte and 128-byte words.

A WRAP container that crosses into another target's window must be cut there: every beat answers
from its own target, and the map lists the start-word stores the targets keep.
"""
from collections import Counter, defaultdict
import json
from pathlib import Path
import subprocess
import sys
import tempfile

from sim_engine import Simulation, generated_rtl
from stripe_bench import axi4_target_bfm, axi_initiator_helpers, port_decls_and_conns


def nested(word, owned):
    """t0 holds 0x1000 to 0x1fff, t1 nested windows leave t0 the top owned bytes."""
    ordinary, base, size = [(0x1000, 0x1000, "t0", 0x0)], 0x1000, 0x800
    while size >= owned:
        ordinary.append((base, size, "t1", base - 0x1000))
        base, size = base + size, size // 2
    return dict(dw=8 * word, bs=word // 2, aw=13, lw=8, axi3=False, bursts=(1, 2), writes=False,
                word=word, default="auto", targets=["t0", "t1"], stripes=[], ordinary=ordinary,
                starts=[0x2000 - n * word // 2 for n in (4, 3, 2, 1, 6, 5, 8)])


MISS = dict(dw=512, bs=32, aw=32, lw=8, axi3=False, bursts=(1, 2), writes=False, word=64,
            default="t0", targets=["t0", "t1"], stripes=[],
            ordinary=[(0x0, 0x40, "t0", 0x0), (0x1000000, 0x10000, "t1", 0x0)],
            starts=[0x2020, 0x2000, 0x2040, 0x20, 0x0, 0x1000020, 0x1000000])
# Each case and the start-word stores its map lists per target.
CASES = {
    "edge64": (nested(64, 0x80), [("t0", 6), ("t1", 6)]),
    "word64": (nested(64, 0x40), [("t0", 0), ("t1", 6)]),
    "edge128": (nested(128, 0x100), [("t0", 6), ("t1", 6)]),
    "word128": (nested(128, 0x80), [("t0", 0), ("t1", 6)]),
    "miss_named": (MISS, [("t0", 0), ("t1", 6)]),
    "miss_auto": (dict(MISS, default="auto"), [("t0", 0), ("t1", 6)]),
    # The nested layout behind a 64-bit source on the default word.
    "narrow": (dict(dw=64, bs=8, aw=13, lw=8, axi3=False, bursts=(0, 1, 2), writes=True, word=0,
                    default="auto", targets=["t0", "t1"], stripes=[], starts=None,
                    ordinary=nested(64, 0x40)["ordinary"]), []),
    # 64 B wide node with 512-bit AXI4 outer window and nested 128-bit AHB-Lite window on 32 B node.
    "ahb_nest64": (dict(
        dw=512, bs=64, aw=32, lw=8, axi3=False, bursts=(1, 2), writes=True, word=0,
        default="auto", targets=["t0", "t1"], stripes=[],
        starts=[0x1000, 0x1040, 0x1080, 0x10c0], counts=(1, 2, 4, 8),
        ordinary=[(0x1000, 0x1000, "t0", 0x0), (0x1000, 0x80, "t1", 0x0)],
        target_specs=dict(
            t0=dict(protocol="axi4", dw=512, aw=28, iw=6, lw=8),
            t1=dict(protocol="ahb_lite", dw=128, aw=28),
        ),
        topology=dict(
            request=dict(
                nodes=[dict(name="nw", clock_domain="main", transport_word_bytes=64),
                       dict(name="ns", clock_domain="main", transport_word_bytes=32)],
                links=[dict(from_="nw", to="ns")],
                entries=[dict(endpoint="cpu", node="nw")],
                exits=[dict(endpoint="t0", node="nw"), dict(endpoint="t1", node="ns")],
            ),
            response=dict(
                nodes=[dict(name="rw", clock_domain="main", transport_word_bytes=64),
                       dict(name="rs", clock_domain="main", transport_word_bytes=32)],
                links=[dict(from_="rs", to="rw")],
                entries=[dict(endpoint="t0", node="rw"), dict(endpoint="t1", node="rs")],
                exits=[dict(endpoint="cpu", node="rw")],
            ),
        ),
    ), []),
    # 128-bit AXI4 outer window with nested 128-bit AHB-Lite window at its base.
    "ahb_nest128": (dict(
        dw=128, bs=16, aw=32, lw=8, axi3=False, bursts=(1, 2), writes=True, word=0,
        default="auto", targets=["t0", "t1"], stripes=[],
        starts=[0x1000, 0x1070, 0x1080, 0x10c0], counts=(1, 2, 4, 8, 16),
        ordinary=[(0x1000, 0x1000, "t0", 0x0), (0x1000, 0x80, "t1", 0x0)],
        target_specs=dict(
            t0=dict(protocol="axi4", dw=128, aw=28, iw=6, lw=8),
            t1=dict(protocol="ahb_lite", dw=128, aw=28),
        ),
    ), []),
}

def decode(c, address):
    # Smaller windows first, as nested mappings decode.
    for base, size, target, local in sorted(c["ordinary"], key=lambda w: w[1]):
        if base <= address < base + size:
            return target, local + address - base
    return None


def extents(c):
    out = {}
    for base, size, grain, members in c["stripes"]:
        for target, local in members:
            lo, hi = out.get(target, (local, local))
            out[target] = (min(lo, local), max(hi, local + size // len(members)))
    for base, size, target, local in c["ordinary"]:
        lo, hi = out.get(target, (local, local))
        out[target] = (min(lo, local), max(hi, local + size))
    return out


def definition(c):
    def port(name, width):
        p = dict(name=name, protocol="axi4", clock_domain="main", data_width=c["dw"],
                 address_width=width, id_width=4, len_width=8)
        if c["word"]:
            p["max_outstanding"] = 8
        return p

    source = port("cpu", c["aw"])
    if c["axi3"]:
        source.update(protocol="axi3", len_width=4)
    source["max_outstanding"] = 8 if c["word"] else 4
    if c["default"] != "auto":
        source["default_target"] = c["default"]
    width = {}
    for base, size, grain, members in c["stripes"]:
        for target, _ in members:
            width[target] = min(width.get(target, 32), 33 - len(members).bit_length())
    targets = []
    specs = c.get("target_specs", {})
    for name in c["targets"]:
        if name in specs:
            sp = specs[name]
            t = dict(name=name, protocol=sp["protocol"], clock_domain="main",
                     data_width=sp["dw"], address_width=sp["aw"], attributes="amba")
            if sp["protocol"] in ("axi4", "axi3"):
                t["id_width"] = sp["iw"]
                t["len_width"] = sp["lw"]
        else:
            t = dict(port(name, width.get(name, 31) if not c["word"] else 24), id_width=8)
            t["attributes"] = "amba"
        maps = [dict(base=hex(b), size=hex(s), local_address=hex(l))
                for b, s, n, l in c["ordinary"] if n == name]
        if maps:
            t["mappings"] = maps
        targets.append(t)
    d = dict(schema_version=10, name="probe", address_width=32, reset_ports=[dict(name="aresetn")],
             clock_domains=[dict(name="main", clock_port="aclk", reset_port="aresetn", gated=False)],
             initiators=[source], targets=targets, connectivity="all",
             output=dict(backend="verilog", language="verilog_2001"))
    if c["word"]:
        d["transport"] = dict(transport_word_bytes=c["word"])
    if c.get("topology"):
        def norm_graph(g):
            return dict(
                nodes=g["nodes"],
                links=[{"from": lk["from_"], "to": lk["to"]} for lk in g["links"]],
                entries=g["entries"],
                exits=g["exits"],
            )
        d["topology"] = dict(request=norm_graph(c["topology"]["request"]),
                             response=norm_graph(c["topology"]["response"]))
    if c["stripes"]:
        d["address_stripes"] = [
            dict(name=f"s{k}", base=hex(b), size=hex(s), stripe_bytes=g,
                 members=[dict(target=t, local_address=hex(l)) for t, l in m])
            for k, (b, s, g, m) in enumerate(c["stripes"])]
    return d


def transactions(c):
    bs = c["bs"]
    if c["starts"]:
        starts = c["starts"]
        counts = c.get("counts", (1, 2, 4, 8))
    else:
        edges = set()
        for base, size, grain, members in c["stripes"]:
            edges.update({base, base + size})
            edges.update(base + i * grain for i in range(1, 2 * len(members) + 1))
            edges.update(range((base + 4095) & ~4095, base + size, 4096))
        for base, size, _, _ in c["ordinary"]:
            edges.update({base, base + size})
        starts = sorted({e + o for e in edges for o in (-24, -16, -8, 0, 8)})
        counts = (1, 2, 4, 8, 16)
    for start in starts:
        for count in counts:
            for burst in c["bursts"]:
                if burst == 2 and count == 1:
                    continue
                span = count * bs
                lo = start if burst != 2 else start // span * span
                if burst == 2 and count not in (2, 4, 8, 16):
                    continue
                if burst == 1 and lo // 4096 != (lo + span - 1) // 4096:
                    continue
                if burst == 2 and start % bs:
                    continue
                if burst == 0:
                    addresses = [start] * count
                elif burst == 1:
                    addresses = [start + bs * k for k in range(count)]
                else:
                    addresses = [lo + (start - lo + bs * k) % span for k in range(count)]
                yield start, count, burst, addresses


def beat_address(start, count, burst, k, bs):
    if burst == 0:
        return start
    if burst == 1:
        return start + bs * k
    span = count * bs
    lo = start // span * span
    return lo + (start - lo + bs * k) % span


def byte(i, local):
    return (local ^ (local >> 8) ^ (61 * i + 83)) & 255


def payload(tx, beat, dw=64):
    if dw == 64:
        return ((0xf3a52d19 ^ tx) << 32) | (0x1d5ba973 ^ (tx * 257 + beat))
    val = 0
    for w in range(dw // 32):
        lane = ((0xf3a52d19 ^ ((tx * 131 + w * 17) & 0xffffffff))
                ^ (0x1d5ba973 ^ ((tx * 257 + beat * 31 + w) & 0xffffffff))) & 0xffffffff
        val |= lane << (32 * w)
    return val


def ahb_lite_target_bfm(name, dw, aw, low, size, decl_text):
    nb = dw // 8
    p = f"nl_t_{name}_"
    hsel = f"{p}hsel" if f"{p}hsel" in decl_text else "1'b1"
    hready_in = f"{p}hready" if f"{p}hready" in decl_text else "1'b1"
    hreadyout = f"{p}hreadyout" if f"{p}hreadyout" in decl_text else f"{p}hready"
    return f"""
reg [7:0] {name}_mem [0:{size - 1}];
reg {name}_dp, {name}_dw;
reg [{aw - 1}:0] {name}_da;
reg [2:0] {name}_ds;
integer {name}_acc_cnt, {name}_wi, {name}_ri;
wire [{nb - 1}:0] {name}_lanes = (({nb + 1}'d1 << (1 << {name}_ds)) - 1) << ({name}_da % {nb});
always @(posedge aclk) begin
  if (!aresetn) begin
    {name}_dp <= 1'b0;
    {name}_dw <= 1'b0;
    {name}_da <= 0;
    {name}_ds <= 0;
    {name}_acc_cnt <= 0;
    {hreadyout} <= 1'b1;
    {p}hresp <= 1'b0;
    {p}hrdata <= 0;
  end else begin
    {hreadyout} <= 1'b1;
    {p}hresp <= 1'b0;
    if ({name}_dp && {name}_dw) begin
      for ({name}_wi = 0; {name}_wi < {nb}; {name}_wi = {name}_wi + 1)
        if ({name}_lanes[{name}_wi])
          {name}_mem[(({name}_da - {low}) / {nb} * {nb} + {name}_wi) % {size}] = {p}hwdata[8 * {name}_wi +: 8];
    end
    if ({hsel} && {hready_in} && {p}htrans[1]) begin
      {name}_dp <= 1'b1;
      {name}_dw <= {p}hwrite;
      {name}_da <= {p}haddr;
      {name}_ds <= {p}hsize;
      {name}_acc_cnt <= {name}_acc_cnt + 1;
      if (!{p}hwrite) begin
        for ({name}_ri = 0; {name}_ri < {nb}; {name}_ri = {name}_ri + 1)
          {p}hrdata[8 * {name}_ri +: 8] <= {name}_mem[(({p}haddr - {low}) / {nb} * {nb} + {name}_ri) % {size}];
      end
    end else begin
      {name}_dp <= 1'b0;
    end
  end
end
"""


def exercise(cli, work, name):
    c, want = CASES[name]
    cfg = definition(c)
    work.mkdir()
    path = work / "design.yaml"
    path.write_text(json.dumps(cfg))
    out = work / "out"
    gen = subprocess.run([cli, "generate", path, "--out-dir", out], capture_output=True, text=True)
    assert gen.returncode == 0, (name, gen.stdout, gen.stderr)
    rtl = out / "nocloom_probe.v"
    (work / "network.v").write_text(generated_rtl(rtl))
    mp = json.loads(next(out.glob("*.map.json")).read_text())
    stores = [(r.get("target"), r.get("stores")) for r in mp.get("network", {}).get("wrap_start_words", [])]
    print(f"RESULT {name} stores {stores}", flush=True)
    assert stores == want, (name, stores, want)
    decl, connect = port_decls_and_conns(rtl, "nocloom_probe")
    dw, bs, sb = c["dw"], c["bs"], c["dw"] // 8
    size = bs.bit_length() - 1
    helpers = axi_initiator_helpers("cpu", "aclk", dw, 4, c["lw"], 0, 1, "1234", axi3=c["axi3"])
    ext = extents(c)
    index = {t["name"]: i for i, t in enumerate(cfg["targets"])}
    models, monitors, initial, final_checks = [], [], [], []
    for i, target in enumerate(cfg["targets"]):
        tname = target["name"]
        low, high = ext.get(tname, (0, 64))
        if target["protocol"] == "ahb_lite":
            models.append(ahb_lite_target_bfm(
                tname, target["data_width"], target["address_width"], low, high - low, decl))
            final_checks.append(
                f'if ({tname}_acc_cnt == 0) $fatal(1, "{tname} AHB target received zero accesses");')
        else:
            models.append(axi4_target_bfm(tname, i, "aclk", "aresetn", target["data_width"],
                                          target["address_width"], target["id_width"],
                                          target["len_width"], low, high - low, 1 << 22, 2, "ACE1"))
        initial.append(f"for (j=0; j<{high - low}; j=j+1) {tname}_mem[j] = "
                       f"(j+{low}) ^ ((j+{low}) >> 8) ^ {61*i+83};")
        if dw == 64:
            monitors.append(f"""
always @(posedge aclk) begin
  if (nl_t_{tname}_wvalid && nl_t_{tname}_wready)
    $fdisplay(trace, "W %0d {i} %h %h %h", tx, {tname}_w_addr, nl_t_{tname}_wstrb, nl_t_{tname}_wdata);
  if (nl_t_{tname}_rvalid && nl_t_{tname}_rready)
    $fdisplay(trace, "R %0d {i} %h", tx, {tname}_r_addr);
end""")
    if dw == 64:
        wbuf_fill = """        for (k=0; k<count; k=k+1) begin
          cpu_sbuf[k]=8'hff;
          cpu_wbuf[k]={32'hf3a52d19 ^ tx, 32'h1d5ba973 ^ (tx * 32'd257 + k)};
        end"""
    else:
        lanes32 = dw // 32
        wbuf_fill = f"""        for (k=0; k<count; k=k+1) begin
          cpu_sbuf[k]={{{sb}{{1'b1}}}};
          for (w=0; w<{lanes32}; w=w+1)
            cpu_wbuf[k][w*32 +: 32] = (32'hf3a52d19 ^ (tx * 32'd131 + w * 32'd17)) ^ (32'h1d5ba973 ^ (tx * 32'd257 + k * 32'd31 + w));
        end"""
    (work / "tb.sv").write_text(f"""`timescale 1ns/1ps
module tb;
{decl}
nocloom_probe dut({connect});
initial aclk=0;
always #5 aclk=~aclk;
reg [7:0] ref_mem[0:0];
reg ref_written[0:0];
integer j, k, w, tx, vectors, trace, count, burst, wr, resp, rc;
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
{wbuf_fill}
        write_cpu(addr, count-1, {size}, burst, 0, 0, resp, 0);
        $fdisplay(trace, "B %0d %0d", tx, cpu_bresp);
      end else begin
        read_check_cpu(addr, count-1, {size}, burst, 0, 0, 3, 0);
        for (k=0; k<count; k=k+1)
          $fdisplay(trace, "S %0d %0d %h %h", tx, k, cpu_rresp[k], cpu_rbuf[k]);
      end
    end
  end
  {chr(10).join(final_checks)}
  $fclose(trace);
  $display("CHECK_PASS");
  $finish;
end
initial begin #3000000; $display("HANG at tx %0d addr %h count %0d burst %0d", tx, addr, count, burst); $fatal(1, "transaction timeout"); end
endmodule
""")
    commands, ordered, expected, memory = [], [], defaultdict(list), {}
    for start, count, burst, addresses in transactions(c):
        mapped = [[decode(c, a + b) for b in range(bs)] for a in addresses]
        whole = [m[0] if all(x is not None for x in m) else None for m in mapped]
        for wr in ((0, 1, 0) if c["writes"] else (0,)):
            tx = len(commands)
            ordered.append(burst == 1)
            resp = 3 if None in whole else 0
            commands.append(f"{tx} {start:x} {count} {burst} {wr} {resp}")
            if wr:
                expected["B", tx].append((resp,))
            for k, loc in enumerate(whole):
                if not wr:
                    if loc:
                        value = memory.get(loc)
                        if value is None:
                            value = sum(byte(index[loc[0]], loc[1] + b) << (8 * b) for b in range(bs))
                    else:
                        value = 0
                    expected["S", tx].append((k, 0 if loc else 3, value))
                    if loc and dw == 64:
                        expected["R", tx].append((index[loc[0]], loc[1]))
                elif loc:
                    memory[loc] = payload(tx, k, dw)
                    if dw == 64:
                        expected["W", tx].append((index[loc[0]], loc[1], 255, memory[loc]))
    (work / "vectors.txt").write_text("\n".join(commands) + "\n")
    try:
        result = Simulation(work, "network.v", run_timeout=900).run()
    except Exception as exc:
        print(f"RESULT {name} simexc {exc!r}"[:400], flush=True)
        raise SystemExit(1)
    if result.returncode != 0:
        print(f"RESULT {name} simfail {result.stdout[-1500:]}", flush=True)
        raise SystemExit(1)
    actual = defaultdict(list)
    for line in (work / "trace.txt").read_text().splitlines():
        tag, number, *values = line.split()
        row = tuple(int(v, 10 if k == 0 else 16) for k, v in enumerate(values))
        actual[tag, int(number)].append(row)
    bad = []
    for key in sorted(expected.keys() | actual.keys()):
        a, b = actual[key], expected[key]
        if key[0] == "S":
            # Keep the beat bytes only.
            start, count, burst = commands[key[1]].split()[1:4]
            lanes = []
            for (k, rresp, data) in a:
                adr = beat_address(int(start, 16), int(count), int(burst), k, bs)
                lanes.append((k, rresp, (data >> (8 * (adr % sb))) & ((1 << (8 * bs)) - 1) if rresp == 0 else 0))
            a = lanes
            b = [(k, r, v if r == 0 else 0) for k, r, v in b]
        same = a == b if (ordered[key[1]] or key[0] in ("S", "B")) else Counter(a) == Counter(b)
        if not same:
            bad.append((commands[key[1]], key[0], a[:6], b[:6]))
    print(f"RESULT {name} bursts {len(commands)} mismatches {len(bad)}", flush=True)
    for item in bad[:12]:
        print("MISMATCH", item, flush=True)
    if bad:
        raise SystemExit(1)


def main():
    cli, parent, *names = sys.argv[1:]
    root = Path(tempfile.mkdtemp(dir=parent))
    for name in names or CASES:
        exercise(cli, root / name, name)


if __name__ == "__main__":
    main()
