"""Reads of several transfers and a declared wait of their target.

Each case is a network with one external component that declares one wait. A target without
bursts answers a longer read in several transfers, and the response returns as one packet that
keeps its path between two transfers. The check of declared waits must reject the cases
that a component that keeps its declaration can stop, and accept the others.

Every case is generated without the declaration and with it. The simulation uses the first
netlist and a component that keeps the wait as the declaration allows: the waiting channel
starts no transfer while the awaited channel has an offer that the network has not taken.
Whether a network stops depends on the timing of the component, so a case names one of three
ways that are all inside the declaration:
  way 0  the waiting target answers at once and uses its wait each time
  way 1  it takes some cycles for each transfer, as any target can, and uses its wait each time
  way 2  as way 1, but it uses its wait for every second transfer only: the first transfer of
         a longer read is then in the network when the wait begins
Every other endpoint is always ready, and no endpoint stops inside a transfer.
  rejected   generation fails with NCL_COMPONENT_WAIT_CYCLE, and the simulation stops
  accepted   generation succeeds, and the simulation completes
A stopped simulation must complete after the component stops waiting.
"""
import argparse
import json
import re
import subprocess
from pathlib import Path

from sim_engine import Simulation

BURSTS, BEATS, LAG = 4, 8, 24


def target(name, protocol, depth, base, access="read_write", split=False, fixed=False):
    return dict(name=name, protocol=protocol, depth=depth, base=base, access=access, split=split,
                fixed=fixed)


def initiator(name, access, depth, reach, reads=(), writes=(), default=None, wide=False, ids=4,
              node=None, delay=(0, 0), length=8, burst=1, size=None):
    return dict(name=name, access=access, depth=depth, reach=reach, reads=list(reads),
                writes=list(writes), default=default, wide=wide, ids=ids, node=node, delay=delay,
                length=length, burst=burst, size=size)


def bridge(rejected, protocol="axi4_lite", depth=4, beats=4, paths="shared", ids=4, levels=False,
           wide=False, channel="response", limit=None, burst=1, fixed=False,
           size=None, offset=0, contexts=1):
    """cpu reads the inlet of a bridge (target inlet). The outlet of the bridge (initiator
    outlet) and cpu use the same memory. The inlet waits for the request of the outlet. The
    outlet has requests for the whole run and the inlet is slow, so the inlet can wait in the
    middle of a read while answers of the memory return to cpu. cpu has bursts only where it
    reads with more than one beat. burst is the AxBURST value of its reads, size
    their AxSIZE and offset the start of its bursts within an aligned block."""
    reads = [(0x100 + offset + 0x40 * (k % 8), beats) if k % 10 == 0 else (0x10100, 1) for k in range(20)]
    ends = [initiator("cpu", "read_write", depth, ["inlet", "mem"], reads, [(0x10200, 1)] * 20,
                      wide=wide, ids=ids, delay=(37, 11), length=8 if beats > 1 else 0,
                      burst=burst, size=size),
            initiator("outlet", "read_write", 1, ["mem"], [(0x10300, 1)] * 60,
                      [(0x10400, 1)] * 60, delay=(5, 23))]
    if levels:
        ends.append(initiator("other", "read_write", 1, ["mem"], [(0x10500, 1)] * 40,
                              [(0x10600, 1)] * 40, delay=(17, 29)))
        for end in ends:
            end["node"] = "s1" if end["name"] == "outlet" else "s0"
    return dict(rejected=rejected, paths=paths, nodes=["s0", "s1"] if levels else [],
                targets=[target("inlet", protocol, contexts, 0, fixed=fixed),
                         target("mem", "axi4", 1, 1 << 16)],
                initiators=ends, limits=[("cpu", "inlet", limit)] if limit else [],
                wait=(("target", "inlet", channel), ("initiator", "outlet", "request")))


def pairs(text):
    return [(int(a, 16), int(b)) for a, b in (item.split(":") for item in text.split())]


CASES = {
    # cpu keeps four requests in flight and reads the inlet in bursts of four beats. With single
    # beats cpu has len_width 0, so the definition has no longer read.
    "bursts": bridge(True),
    "single_beats": bridge(False, beats=1),
    "one_in_flight": bridge(False, depth=1),
    "packet_limit": bridge(False, limit=4),
    # A packet limit does not cut a FIXED burst. The inlet serves its beats one at a time.
    "fixed_packet_limit": bridge(True, limit=4, burst=0, fixed=True),
    "fixed_one_in_flight": bridge(False, limit=4, burst=0, fixed=True, depth=1),
    # Without the option the burst fails at the network and the inlet gets no transfer.
    "fixed_refused": bridge(False, limit=4, burst=0),
    "apb_fixed_packet_limit": bridge(True, protocol="apb4", limit=4, burst=0, fixed=True),
    "apb_bursts": bridge(True, protocol="apb4"),
    "apb_one_in_flight": bridge(False, protocol="apb4", depth=1),
    # TL-UH messages are naturally aligned, so 12 bytes from 0x4 take two of them.
    "tl_uh_unaligned": bridge(True, protocol="tl_uh", beats=3, offset=4),
    "tl_uh_packet_limit": bridge(False, protocol="tl_uh", beats=3, offset=4, limit=4),
    # Three byte beats from 0x1. An AHB outlet serves them one at a time, other outlets read the
    # word once.
    "ahb_narrow_packet_limit": bridge(True, protocol="ahb_lite", beats=3, offset=1, size=0, limit=4),
    "tl_ul_narrow_packet_limit": bridge(True, protocol="tl_ul", beats=3, offset=1, size=0, limit=4),
    "tl_ul_contexts_narrow_packet_limit": bridge(False, protocol="tl_ul", beats=3, offset=1, size=0,
                                                 limit=4, contexts=2),
    "tl_uh_narrow_packet_limit": bridge(False, protocol="tl_uh", beats=3, offset=1, size=0, limit=4),
    "lite_narrow_packet_limit": bridge(False, beats=3, offset=1, size=0, limit=4),
    "apb_narrow_packet_limit": bridge(False, protocol="apb4", beats=3, offset=1, size=0, limit=4),
    "ahb_single_beats": bridge(False, protocol="ahb_lite", beats=1),
    # Separate paths: a read answer of another ID waits behind the packet, a write answer does not.
    "separate_two_ids": bridge(True, paths="separate"),
    "separate_one_read_key": bridge(False, paths="separate", ids=0),
    # One 64-bit beat is two transfers of a 32-bit inlet.
    "wide_one_beat": bridge(True, wide=True, beats=1),
    "request_waits": bridge(True, channel="request"),
    # Two initiators share the response link: one request in flight at cpu is not enough.
    "shared_link": bridge(True, levels=True, depth=1),
    "shared_link_single_beats": bridge(False, levels=True, depth=1, beats=1),
}


def definition(case, declared):
    lines = ["schema_version: 10", "name: held", "address_width: 32",
             f"read_write: {case['paths']}", "reset_ports: [{name: reset_n}]",
             "test_ports: [{name: test}]",
             "clock_domains: [{name: main, clock_port: clk, reset_port: reset_n, test_port: test}]",
             "initiators:"]
    for i in case["initiators"]:
        extra = f", default_target: {i['default']}" if i["default"] else ""
        lines.append(f"  - {{name: {i['name']}, clock_domain: main, protocol: axi4, "
                     f"data_width: {64 if i['wide'] else 32}, id_width: {i['ids']}, "
                     f"len_width: {i['length']}, "
                     f"access: {i['access']}, max_outstanding: {i['depth']}{extra}}}")
    lines.append("targets:")
    for t in case["targets"]:
        extra = f"protocol: {t['protocol']}"
        if t["protocol"] == "axi4":
            extra += f", id_width: 8, len_width: 8, max_outstanding: {t['depth']}"
        elif t["protocol"] == "tl_uh":
            extra += ", size_width: 4, max_transfer_bytes: 4096"
        if t["protocol"] in ("axi4_lite", "tl_ul") and t["depth"] > 1:
            extra += f", max_outstanding: {t['depth']}"
        if t["split"]:
            extra += f", capacity_split: {{reads: {t['depth'] // 2}, writes: {t['depth'] // 2}}}"
        if t["fixed"]:
            extra += ", fixed_bursts: single"
        if t["access"] != "read_write":
            extra += f", access: {t['access']}"
        lines.append(f"  - {{name: {t['name']}, clock_domain: main, data_width: 32, "
                     f"{'' if t['protocol'].startswith('tl_') else 'attributes: amba, '}{extra}, "
                     f"mappings: [{{base: '0x{t['base']:x}', size: '0x10000'}}]}}")
    lines.append("connectivity:")
    lines += [f"  {i['name']}: [{', '.join(i['reach'])}]" for i in case["initiators"]]
    if case["limits"]:
        lines += ["transport:", "  packet_limits:"]
        lines += [f"    - {{source: {s}, target: {t}, max_bytes: {n}}}" for s, t, n in case["limits"]]
    nodes = case["nodes"]
    if nodes:
        sources = [(i["name"], i["node"]) for i in case["initiators"]]
        sinks = [(t["name"], nodes[-1]) for t in case["targets"]]
        lines.append("topology:")
        for graph, sides in (("request", (sources, sinks)), ("response", (sinks, sources))):
            order = nodes if graph == "request" else nodes[::-1]
            lines += [f"  {graph}:", f"    nodes: [{', '.join('{name: %s}' % n for n in nodes)}]",
                      "    links: [%s]" % ", ".join("{from: %s, to: %s}" % link
                                                    for link in zip(order, order[1:]))]
            for key, listed in zip(("entries", "exits"), sides):
                lines.append(f"    {key}:")
                lines += [f"      - {{endpoint: {n}, node: {at}}}" for n, at in listed]
    lines.append("output: {backend: verilog, language: verilog_2001}")
    if declared:
        waiter, awaited = case["wait"]
        ends = {kind: sorted({e[1] for e in case["wait"] if e[0] == kind})
                for kind in ("initiator", "target")}
        lines += ["external_components:", "  - name: part",
                  f"    initiators: [{', '.join(ends['initiator'])}]",
                  f"    targets: [{', '.join(ends['target'])}]", "    waits:",
                  f"      - channel: {{{waiter[0]}: {waiter[1]}, direction: {waiter[2]}}}",
                  f"        waits_for: {{{awaited[0]}: {awaited[1]}, direction: {awaited[2]}}}"]
    return "\n".join(lines) + "\n"


def testbench(case, module, ports):
    waiter, awaited = case["wait"]
    pins, links, inputs, wires = {}, [], [], []
    for port in ports:
        name, end = port["name"], port["endpoint"]
        pins.setdefault(end, {})[port["signal"]] = name
        kind = end.split(":")[0]
        links.append(f".{name}({'clk' if kind == 'domain' else 'reset_n' if kind == 'reset' else name})")
        if kind not in ("domain", "reset"):
            (inputs if port["direction"] == "input" else wires).append((name, port["width"]))
    driven, state, body, moves, done = {}, [], [], [], []
    for group in pins.values():
        moves += [f"({name} && {group[key[:-5] + 'ready']})" for key, name in group.items()
                  if key.endswith("valid") and key[:-5] + "ready" in group]
        if "htrans" in group:
            moves.append(f"({group['htrans']}[1] && {group['hready']})")
        if "psel" in group:
            moves.append(f"({group['psel']} && {group['penable']} && {group['pready']})")

    def pending(kind, name):
        p = pins[f"{kind}:{name}"]
        keys = ("ar", "aw") if kind == "initiator" else ("r", "b")
        return " || ".join(f"({p[k + 'valid']} && !{p[k + 'ready']})"
                           for k in keys if k + "valid" in p) or "1'b0"

    def gate(kind, name, direction):
        return "blocked" if waiter == (kind, name, direction) else "1'b0"

    def assign(pin, value):
        return f"{pin}={value};" if pin else ""

    state.append("reg blocked=0;")
    body.append(f"always @(posedge clk) blocked <= !free && ({pending(awaited[0], awaited[1])});")
    for t in case["targets"]:
        n, p = t["name"], pins[f"target:{t['name']}"]
        hold_q, hold_s = gate("target", n, "request"), gate("target", n, "response")
        # The waiting target is slow, which any target can be: the packet of a read of several
        # transfers then stays on its path for many cycles.
        slow = waiter[:2] == ("target", n) and case.get("way", 2) > 0
        # It also uses its wait for every second transfer only, which it may: the first transfer
        # of a longer read is then in the network when the wait begins. alt is the parity of the
        # transfers that the target has taken.
        state.append(f"reg [7:0] {n}_lag=0; reg {n}_alt=0;")
        if slow and case.get("way", 2) == 1:
            hold_q, hold_s = f"(({hold_q}) || {n}_lag!=0)", f"(({hold_s}) || {n}_lag!=0)"
        elif slow:
            apb = "psel" in p
            hold_q = f"(({hold_q}) && {'!' if apb else ''}{n}_alt || {n}_lag!=0)"
            hold_s = f"(({hold_s}) && !{n}_alt || {n}_lag!=0)"
        if "psel" in p:
            driven[p["pready"]] = f"!({hold_q}) && !({hold_s})"
            taken = f"({p['psel']} && !{p['penable']})"
            starts = taken
        elif "htrans" in p:
            taken = starts = f"({p['hsel']} && {p['htrans']}[1] && {p['hready']})"
            state.append(f"reg {n}_data=0, {n}_go=0;")
            driven[p["hreadyout"]] = f"!{n}_data || {n}_go"
            body.append(f"""always @(posedge clk) begin
 if(!reset_n) begin {n}_data<=0; {n}_go<=0; end
 else if({p['hready']}) begin {n}_data<={taken}; {n}_go<=0; end
 else if({n}_data && !{n}_go && !({hold_s})) {n}_go<=1;
end""")
        elif "a_valid" in p:
            # Only reads reach this target. It takes one message at a time.
            taken = f"({p['a_valid']} && {p['a_ready']})"
            starts = f"{taken} || ({p['d_valid']} && {p['d_ready']})"
            state.append(f"reg {n}_busy=0, {n}_go=0; reg [12:0] {n}_left=0; reg [7:0] {n}_size=0, {n}_id=0;")
            driven |= {p["a_ready"]: f"!{n}_busy && !({hold_q})", p["d_valid"]: f"{n}_go",
                       p["d_opcode"]: "3'd1", p["d_size"]: f"{n}_size"}
            if "d_source" in p:
                driven[p["d_source"]] = f"{n}_id"
            body.append(f"""always @(posedge clk) begin
 if({taken}) begin
  if({p['a_opcode']}!=4) begin $display("RESULT write"); $finish; end
  {n}_busy<=1; {n}_size<={p['a_size']}; {n}_id<={p.get('a_source', 0)};
  {n}_left<=({p['a_size']}>2) ? (13'd1 << ({p['a_size']}-2)) : 13'd1;
 end
 if({n}_busy && !{n}_go && !({hold_s})) {n}_go<=1;
 if({p['d_valid']} && {p['d_ready']}) begin {n}_left<={n}_left-1; if({n}_left==1) begin {n}_busy<=0; {n}_go<=0; end end
end""")
        else:
            taken = " || ".join(f"({p[k + 'valid']} && {p[k + 'ready']})" for k in ("ar", "aw") if k + "valid" in p)
            starts = " || ".join(f"({p[k + 'valid']} && {p[k + 'ready']})" for k in ("ar", "aw", "r", "b") if k + "valid" in p)
        body.append(f"always @(posedge clk) begin if({taken}) {n}_alt<=!{n}_alt; "
                    f"if({starts}) {n}_lag<={LAG if slow else 0}; else if({n}_lag!=0) {n}_lag<={n}_lag-1; end")
        if "awvalid" in p:
            state.append(f"reg {n}_aw=0, {n}_w=0, {n}_inw=0, {n}_bgo=0; reg [7:0] {n}_id=0;")
            driven |= {p["awready"]: f"!{n}_aw && !({hold_q})",
                       p["wready"]: f"!{n}_w && ({n}_inw || !({hold_q}))", p["bvalid"]: f"{n}_bgo"}
            if "bid" in p:
                driven[p["bid"]] = f"{n}_id"
            last = p.get("wlast", "1'b1")
            body.append(f"""always @(posedge clk) begin
 if({p['awvalid']} && {p['awready']}) begin {n}_id<={p.get('awid', 0)}; {n}_aw<=1; end
 if({p['wvalid']} && {p['wready']}) begin {n}_inw<=!{last}; if({last}) {n}_w<=1; end
 if({n}_aw && {n}_w && !{n}_bgo && !({hold_s})) {n}_bgo<=1;
 if({p['bvalid']} && {p['bready']}) begin {n}_aw<=0; {n}_w<=0; {n}_bgo<=0; end
end""")
        if "arvalid" in p:
            state.append(f"reg {n}_r=0, {n}_rgo=0; reg [7:0] {n}_rid=0; reg [8:0] {n}_left=0;")
            driven |= {p["arready"]: f"!{n}_r && !({hold_q})", p["rvalid"]: f"{n}_rgo"}
            if "rid" in p:
                driven[p["rid"]] = f"{n}_rid"
            if "rlast" in p:
                driven[p["rlast"]] = f"{n}_left==1"
            body.append(f"""always @(posedge clk) begin
 if({p['arvalid']} && {p['arready']}) begin {n}_r<=1; {n}_rid<={p.get('arid', 0)}; {n}_left<={p.get('arlen', "8'd0")}+1; end
 if({n}_r && !{n}_rgo && !({hold_s})) {n}_rgo<=1;
 if({p['rvalid']} && {p['rready']}) begin {n}_left<={n}_left-1; if({n}_left==1) begin {n}_r<=0; {n}_rgo<=0; end end
end""")
    for i in case["initiators"]:
        n, p = i["name"], pins[f"initiator:{i['name']}"]
        hold_q, hold_s = gate("initiator", n, "request"), gate("initiator", n, "response")
        size = i["size"] if i["size"] is not None else 3 if i["wide"] else 2
        state.append(f"integer {n}_ar=0, {n}_r=0, {n}_aw=0, {n}_b=0; reg {n}_inr=0;")
        if i["reads"]:
            driven[p["rready"]] = f"{n}_inr || !({hold_s})"
            done.append(f"{n}_r=={len(i['reads'])}")
            calls = "\n".join(f"  {n}_read(32'h{a:x}, {b});" for a, b in i["reads"])
            body.append(f"""always @(posedge clk) if({p['rvalid']} && {p['rready']}) begin
 {n}_inr<=!{p['rlast']}; if({p['rlast']}) {n}_r<={n}_r+1;
end
task {n}_read; input [31:0] address; input integer beats; begin
 while({hold_q}) @(negedge clk);
 {p['araddr']}=address; {assign(p.get('arid'), n + '_ar%4')} {p['arburst']}={i['burst']}; {p['arsize']}={size}; {assign(p.get('arlen'), 'beats-1')} {p['arvalid']}=1;
 @(posedge clk); while({p['arready']}!==1) @(posedge clk); @(negedge clk); {p['arvalid']}=0;
 {n}_ar={n}_ar+1;
end endtask
initial begin wait(go); repeat({i['delay'][0]}) @(negedge clk);
{calls}
end""")
        if i["writes"]:
            driven[p["bready"]] = f"!({hold_s})"
            done.append(f"{n}_b=={len(i['writes'])}")
            calls = "\n".join(f"  {n}_write(32'h{a:x}, {b});" for a, b in i["writes"])
            body.append(f"""always @(posedge clk) if({p['bvalid']} && {p['bready']}) {n}_b<={n}_b+1;
task {n}_write; input [31:0] address; input integer beats; integer j; begin
 while({hold_q}) @(negedge clk);
 {p['awaddr']}=address; {assign(p.get('awid'), n + '_aw%4')} {p['awburst']}=1; {p['awsize']}={size}; {assign(p.get('awlen'), 'beats-1')} {p['awvalid']}=1;
 fork
  begin @(posedge clk); while({p['awready']}!==1) @(posedge clk); @(negedge clk); {p['awvalid']}=0; end
  for(j=0;j<beats;j=j+1) begin
   {p['wvalid']}=1; {p['wdata']}=j; {p['wstrb']}={{{8 if i['wide'] else 4}{{1'b1}}}}; {p['wlast']}=j==beats-1;
   @(posedge clk); while({p['wready']}!==1) @(posedge clk); @(negedge clk); {p['wvalid']}=0;
  end
 join
 {n}_aw={n}_aw+1;
end endtask
initial begin wait(go); repeat({i['delay'][1]}) @(negedge clk);
{calls}
end""")
    names = {w for w, _ in wires}
    declare = [f"{'wire' if n in driven or n in names else 'reg'} [{w - 1}:0] {n}"
               + (f" = {driven[n]};" if n in driven else ";" if n in names else "=0;")
               for n, w in inputs + wires]
    return f"""`timescale 1ns/1ps
module tb;
reg clk=0, reset_n=0, go=0, free=0; always #5 clk=~clk;
integer tick=0, still=0; reg moved=0;
{chr(10).join(state)}
{chr(10).join(declare)}
{module} dut({",".join(links)});
{chr(10).join(body)}
always @(posedge clk) tick<=tick+1;
wire complete = {" && ".join(done)};
always @(posedge clk) if({" || ".join(moves)}) moved=1;
always @(negedge clk) if(tick%500==0) begin
 if(go && !moved) still=still+500; else still=0;
 moved=0;
end
initial begin
 repeat(8) @(negedge clk); reset_n=1; repeat(10) @(negedge clk); go=1;
 while(!complete && still<3000 && tick<60000) @(negedge clk);
 if(complete) $display("RESULT completes t=%0d", tick);
 else if(still>=3000) begin
  free=1; still=0;
  while(!complete && still<3000 && tick<120000) @(negedge clk);
  if(complete) $display("RESULT stops t=%0d", tick); else $display("RESULT stuck t=%0d", tick);
 end else $display("RESULT busy t=%0d", tick);
 $display("NOCLOOM_PASS"); $finish;
end
endmodule
"""


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    wrong = []
    for name, case in CASES.items():
        work = args.work.resolve() / name
        work.mkdir(parents=True, exist_ok=True)
        made = {}
        for key in ("plain", "declared"):
            source = work / f"{key}.yaml"
            source.write_text(definition(case, key == "declared"))
            made[key] = subprocess.run(
                [args.cli, "generate", str(source), "--out-dir", str(work / key)], text=True,
                capture_output=True)
        assert made["plain"].returncode == 0, f"{name}: {made['plain'].stderr}"
        answer = made["declared"].stderr + made["declared"].stdout
        if case["rejected"]:
            assert made["declared"].returncode != 0, f"{name}: accepted"
            assert "NCL_COMPONENT_WAIT_CYCLE" in answer, f"{name}: {answer}"
            assert re.search(r"[Aa] read of target \w+ by initiator \w+", answer), f"{name}: {answer}"
        else:
            assert made["declared"].returncode == 0, f"{name}: {answer}"
        netlist = "\n".join(f.read_text() for f in sorted((work / "plain").glob("*.v")))
        record = json.loads(next((work / "plain").glob("*.map.json")).read_text())
        (work / "network.v").write_text(netlist)
        (work / "tb.sv").write_text(testbench(case, record["module"], record["ports"]))
        run = Simulation(work, "network.v", compile_timeout=240, run_timeout=120,
                         success=("NOCLOOM_PASS",)).run()
        assert run.returncode == 0, f"{name}: {run.stdout[-2000:]}"
        result = re.search(r"RESULT (\w+) t=(\d+)", run.stdout)
        want = "stops" if case["rejected"] else "completes"
        print(name, "rejected" if case["rejected"] else "accepted", result and result[0], flush=True)
        if not result or result[1] != want:
            wrong.append(f"{name}: wants {want}: {run.stdout[-1200:]}")
    assert not wrong, "\n".join(wrong)
    print("NOCLOOM_PASS")


if __name__ == "__main__":
    main()
