"""Same-ID two-part write responses at an AXI5 MTE Standard target, in every order a target can use.

Writes of one AXI ID go to one target. Each write is a tag Match write answered in two parts
(Completion and a separate Match), a tag Match write answered with one combined response, or a
plain write. Completion and combined responses keep write order (IHI 0022 Issue L A12.2.6). A
separate Match keeps no order, so the target ID of a Match write holds the AW of a later Match
write until the earlier one has its Match, and the separate Matches of one ID then arrive in
write order. The bench runs every order of the responses that the target can then produce and
checks each B at the initiator: ID, BRESP, BCOMP and BTAGMATCH, in write order. One
testbench per ID policy runs all orders one after another, with a reset before each.

  axi5_mte_same_id.py --cli CLI --work DIR --writes N [--policy fields|pooled ...]
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import itertools
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import axi5_mte_bench as bench  # noqa: E402
from cross_hardware_sim import simulate  # noqa: E402

KINDS = {'s': 'split', 'm': 'combined', 'x': 'plain'}


def definition(policy, writes):
    return dict(
        schema_version=10, name='mte_same_id', address_width=32, clock_gating=False,
        reset_ports=[dict(name='reset_n')],
        clock_domains=[dict(name='main', clock_port='clk_main', reset_port='reset_n')],
        initiators=[dict(name='cpu', clock_domain='main', protocol='axi5', data_width=64,
                         id_width=3, len_width=8, max_outstanding=4, axi5=dict(mte='standard'))],
        targets=[dict(name='t', clock_domain='main', protocol='axi5', data_width=64,
                      id_width=2 if policy == 'pooled' else 5, id_policy=policy, len_width=8,
                      max_outstanding=max(4, writes), attributes='amba',
                      axi5=dict(mte='standard'),
                      mappings=[dict(base='0x00010000', size='0x10000', local_address='0x0')])],
        transport=dict(data_width=64, max_outstanding=4), connectivity='all',
        output=dict(backend='verilog', language='verilog_2001'))


def orders(writes):
    """Every (kinds, transactions, B beats) the target can produce for `writes` same-ID writes."""
    for kinds in itertools.product('smx', repeat=writes):
        txns, comp, match = [], [], []
        for k, kind in enumerate(kinds):
            result = 3 if k % 2 == 0 else 2  # Pass on even writes, Fail on odd ones
            if kind == 'x':
                txns.append((0, 0)); comp.append((k, 0, 1, 0))
            elif kind == 'm':
                txns.append((3, result)); comp.append((k, 2 if k == 1 else 0, 1, result))
            else:
                txns.append((3, result)); comp.append((k, 2 if k == 1 else 0, 1, 1))
                match.append((k, 3 if k == 1 else 2, 0, result))
        for where in itertools.combinations(range(len(comp) + len(match)), len(match)):
            seq, c, m = [], iter(comp), iter(match)
            for i in range(len(comp) + len(match)):
                seq.append(next(m) if i in where else next(c))
            # AWs leave in write order and a Match write only after the older Match writes of
            # the ID have their Match: a beat cannot come before that.
            matched, possible = set(), True
            for k, _, _, tag in seq:
                last = max((j for j in range(k + 1) if kinds[j] != 'x'), default=None)
                if last is not None and any(kinds[j] != 'x' and j not in matched for j in range(last)):
                    possible = False
                    break
                if tag in (2, 3):
                    matched.add(k)
            if possible:
                name = ''.join(kinds) + '_' + ''.join('M' if i in where else 'C' for i in range(len(seq)))
                yield name, txns, seq


def case_text(index, name, txns, seq):
    """One order: reset, issue the writes, answer with the beats, check every B."""
    n = len(txns)
    setup = '\n'.join(f"  tx_tagop[{k}] = 2'd{t[0]}; exp_tm[{k}] = 2'd{t[1]};"
                      for k, t in enumerate(txns))
    # These nonexclusive AXI codes are ordered OKAY (0), SLVERR (2), DECERR (3).
    exp_resp = [0] * n
    for k, resp, _, _ in seq:
        exp_resp[k] = max(exp_resp[k], resp)
    setup += '\n' + '\n'.join(f"  exp_resp[{k}] = 2'd{exp_resp[k]};" for k in range(n))
    beats = '\n'.join(
        f"          while (naw <= {k}{f' || nw <= {k}' if comp else ''}) @(posedge clk_main);\n"
        f"          @(negedge clk_main); nl_t_t_bid = ids[{k}]; nl_t_t_bresp = 2'd{resp}; "
        f"nl_t_t_bcomp = 1'b{comp}; nl_t_t_btagmatch = 2'd{tag}; nl_t_t_bvalid = 1;\n"
        f"          @(posedge clk_main); while (!nl_t_t_bready) @(posedge clk_main);\n"
        f"          @(negedge clk_main); nl_t_t_bvalid = 0;"
        for k, resp, comp, tag in seq)
    return f"""  // {name}
  current = {index};
{setup}
  start_case;
  hung = 0;
  fork
    begin
      fork
        run_initiator;
        begin : target_{index}
{beats}
        end
      join
    end
    begin
      repeat (2000) @(posedge clk_main);
      hung = 1;
    end
  join_any
  disable fork;
  if (hung) begin
    failed = failed + 1;
    $display("CHECK_FAIL {name}: no progress after 2000 cycles, nb=%0d naw=%0d", nb, naw);
  end else if (case_errors != 0) begin
    failed = failed + 1;
    $display("CHECK_FAIL {name}: %0d wrong B", case_errors);
  end
"""


def bench_text(decls, inits, conn, cases, writes, id_bits):
    n = writes
    body = '\n'.join(case_text(i, name, txns, seq) for i, (name, txns, seq) in enumerate(cases))
    return f"""`timescale 1ns/1ps
module tb;
reg clk_main = 0; always #5 clk_main = ~clk_main;
{decls}
nocloom_mte_same_id dut({conn});
integer failed = 0, case_errors = 0, nb = 0, naw = 0, nw = 0, current = -1, hung = 0;
reg [{id_bits - 1}:0] ids [0:{n - 1}];
reg [1:0] exp_resp [0:{n - 1}];
reg [1:0] exp_tm [0:{n - 1}];
reg [1:0] tx_tagop [0:{n - 1}];
always @(posedge clk_main) if (reset_n && nl_t_t_awvalid && nl_t_t_awready) begin
  ids[naw] = nl_t_t_awid; naw = naw + 1;
end
always @(posedge clk_main)
  if (reset_n && nl_t_t_wvalid && nl_t_t_wready && nl_t_t_wlast) nw = nw + 1;
task start_case;
  begin
    reset_n = 0; nl_i_cpu_awvalid = 0; nl_i_cpu_wvalid = 0; nl_i_cpu_bready = 0; nl_t_t_bvalid = 0;
    nl_t_t_awready = 1; nl_t_t_wready = 1;
    repeat (8) @(negedge clk_main);
    naw = 0; nw = 0; nb = 0; case_errors = 0;
    reset_n = 1; repeat (2) @(posedge clk_main);
  end
endtask
task run_initiator;
  integer k;
  begin
    for (k = 0; k < {n}; k = k + 1) begin
      @(negedge clk_main);
      nl_i_cpu_awid = 3'd1; nl_i_cpu_awaddr = 32'h00010000 + k * 64; nl_i_cpu_awlen = 8'd0;
      nl_i_cpu_awsize = 3'd3; nl_i_cpu_awburst = 2'd1; nl_i_cpu_awcache = 4'b1111;
      nl_i_cpu_awlock = 0; nl_i_cpu_awprot = 3'b010; nl_i_cpu_awtagop = tx_tagop[k];
      nl_i_cpu_awvalid = 1;
      @(posedge clk_main); while (!nl_i_cpu_awready) @(posedge clk_main);
      @(negedge clk_main); nl_i_cpu_awvalid = 0;
      nl_i_cpu_wdata = 64'h1122334455667788 + k; nl_i_cpu_wstrb = 8'hff; nl_i_cpu_wlast = 1;
      nl_i_cpu_wtag = 4'h5; nl_i_cpu_wtagupdate = 1'b0; nl_i_cpu_wvalid = 1;
      @(posedge clk_main); while (!nl_i_cpu_wready) @(posedge clk_main);
      @(negedge clk_main); nl_i_cpu_wvalid = 0;
    end
    nl_i_cpu_bready = 1;
    while (nb < {n}) begin
      @(posedge clk_main);
      if (nl_i_cpu_bvalid) begin
        if (nl_i_cpu_bid !== 3'd1 || nl_i_cpu_bresp !== exp_resp[nb] || nl_i_cpu_bcomp !== 1'b1 ||
            nl_i_cpu_btagmatch !== exp_tm[nb]) begin
          case_errors = case_errors + 1;
          $display("B%0d resp=%0d comp=%0b tagmatch=%0d, expected resp=%0d tagmatch=%0d",
                   nb, nl_i_cpu_bresp, nl_i_cpu_bcomp, nl_i_cpu_btagmatch, exp_resp[nb], exp_tm[nb]);
        end
        nb = nb + 1;
      end
    end
    @(negedge clk_main); nl_i_cpu_bready = 0;
  end
endtask
initial begin
  {inits}
{body}
  if (failed == 0) $display("CHECK_PASS SAME_ID {len(cases)} orders");
  else $display("CHECK_FAIL SAME_ID %0d of {len(cases)} orders", failed);
  $finish;
end
initial begin
  #{40000 * len(cases)};
  $display("CHECK_FAIL TIMEOUT in order %0d nb=%0d naw=%0d", current, nb, naw);
  $finish;
end
endmodule
"""


def check_policy(cli, root, writes, policy):
    cfg = definition(policy, writes)
    cases = list(orders(writes))
    if writes == 1 and policy == 'fields':
        cfg['targets'][0]['max_outstanding'] = 1
        comp, match = (0, 3, 1, 1), (0, 2, 0, 2)
        cases.extend((name, [(3, 2)], seq) for name, seq in (
            ('both_fail_comp_first', [comp, match]), ('both_fail_match_first', [match, comp])))
    work = root / policy
    work.mkdir(parents=True)
    ports = bench.generate_network(cli, work, 'mte_same_id', cfg)
    decls, inits, conn = bench.sv_decls(ports)
    (work / 'tb.sv').write_text(bench_text(decls, inits, conn, cases, writes,
                                           cfg['targets'][0]['id_width']))
    code = simulate(work, work / 'cache')
    log = (work / 'simulation.log').read_text() if (work / 'simulation.log').exists() else ''
    failures = [line for line in log.splitlines() if 'CHECK_FAIL' in line]
    if code != 0 or 'CHECK_PASS SAME_ID' not in log or failures:
        return len(cases), failures[-4:] or ['no pass line, exit %d' % code]
    return len(cases), []


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--cli', required=True)
    ap.add_argument('--work', required=True)
    ap.add_argument('--writes', type=int, required=True, choices=[1, 2, 3])
    ap.add_argument('--policy', action='append', choices=['fields', 'pooled'])
    args = ap.parse_args()
    base = Path(args.work).resolve()
    base.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix='mte-same-id-', dir=base))
    policies = tuple(dict.fromkeys(args.policy or
                                   (['fields'] if args.writes == 1 else ['fields', 'pooled'])))
    with ThreadPoolExecutor(max_workers=len(policies)) as workers:
        results = [workers.submit(check_policy, args.cli, root, args.writes, policy)
                   for policy in policies]
        results = [result.result() for result in results]
    runs = sum(count for count, _ in results)
    failures = [(policy, lines) for policy, (_, lines) in zip(policies, results) if lines]
    for policy, lines in failures:
        print('FAIL', policy, lines)
    print(f'{runs} orders, {len(failures)} policies failed')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
