"""Drive the opcode, domain, cache and tag combinations of IHI 0022 Issue L."""

import argparse
import re
import tempfile
from pathlib import Path

from ace5_opcode_bench import full_axi5, generate_network, run_sim, sv_decls


# A7.3 and A12.13. One row per named AW opcode, including both meanings of 0 and 1.
# The three sets give the permitted nonzero tags at Basic, Simplified and Standard.
# The full-line request used here has a legal shape for each opcode.
AW = (
    ("WriteNoSnoop", 0, "03", "any", False, ("2", "2", "123")),
    ("WriteUniquePtl", 0, "12", "any", False, ("2", "2", "2")),
    ("WriteNoSnoopFull", 1, "03", "normal", False, ("2", "12", "123")),
    ("WriteUniqueFull", 1, "12", "any", False, ("2", "2", "2")),
    ("WriteBackFull", 3, "12", "normal", False, ("2", "12", "12")),
    ("WriteEvictFull", 5, "12", "normal", False, ("1", "1", "1")),
    ("CMO", 6, "012", "normal", True, ("", "", "")),
    ("WriteZero", 7, "0123", "any", True, ("", "", "")),
    ("WriteUniquePtlStash", 8, "12", "normal", False, ("", "", "")),
    ("WriteUniqueFullStash", 9, "12", "normal", False, ("", "", "")),
    ("WritePtlCMO", 10, "012", "normal", False, ("", "12", "12")),
    ("WriteFullCMO", 11, "012", "normal", False, ("", "12", "12")),
    ("StashOnceShared", 12, "012", "normal", True, ("", "", "")),
    ("StashOnceUnique", 13, "012", "normal", True, ("", "", "")),
    ("StashTranslation", 14, "0123", "any", True, ("", "", "")),
    ("Prefetch", 15, "012", "normal", True, ("", "1", "1")),
    ("WriteDeferrable", 16, "3", "noncacheable", False, ("", "", "")),
    ("UnstashTranslation", 17, "0123", "any", True, ("", "", "")),
    ("InvalidateHint", 18, "012", "cacheable", True, ("", "", "")),
    ("Reserved", 19, "", "any", False, ("", "", "")),
)

# A7.4 and A12.11. The read CMO rows return a single R transfer.
AR = (
    ("ReadNoSnoop", 0, "03", "any", False, ("1", "13", "13")),
    ("ReadOnce", 0, "12", "any", False, ("1", "1", "1")),
    ("ReadShared", 1, "12", "normal", False, ("1", "1", "1")),
    ("ReadClean", 2, "12", "normal", False, ("1", "1", "1")),
    ("ReadOnceCleanInvalid", 4, "12", "normal", False, ("", "", "")),
    ("ReadOnceMakeInvalid", 5, "12", "normal", False, ("", "", "")),
    ("CleanShared", 8, "012", "normal", True, ("", "", "")),
    ("CleanInvalid", 9, "012", "normal", True, ("", "", "")),
    ("CleanSharedPersist", 10, "012", "normal", True, ("", "", "")),
    ("MakeInvalid", 13, "012", "normal", True, ("", "", "")),
    ("DVMComplete", 14, "", "any", False, ("", "", "")),
)
LEVELS = ("none", "basic", "simplified", "standard")


def cases(level):
    result = []
    for channel, rows in (("aw", AW), ("ar", AR)):
        for name, opcode, domains, memory, dataless, tags in rows:
            # Opcode zero and one encode different transactions in different domains.
            tested = domains if opcode == 0 or (channel == "aw" and opcode == 1) else "0123"
            for domain in map(int, tested):
                for cache in range(16):
                    normal = bool(cache & 2)
                    cacheable = normal and cache >= 4
                    # A4.3 and A8.7 are manager constraints. Cover negative CACHE checks as
                    # well, but avoid sending unrelated reserved memory type/domain pairs.
                    if cache not in (0, 1, 2, 3, 6, 7, 10, 11, 14, 15):
                        continue
                    legal_cache = (domain == 3 if not normal else
                                   domain != 3 if cacheable else True)
                    cache_ok = {"any": True, "normal": normal, "cacheable": cacheable,
                                "noncacheable": cache < 4}[memory]
                    if not legal_cache and cache_ok:
                        continue
                    for tag in range(1 if level == "none" else 4):
                        tag_ok = not tag or str(tag) in tags[LEVELS.index(level) - 1]
                        if tag and name != "Prefetch":
                            tag_ok &= cacheable and cache & 3 == 3
                        if name in ("WritePtlCMO", "WriteFullCMO") and tag == 1:
                            tag_ok &= domain == 0
                        okay = str(domain) in domains and cache_ok and tag_ok
                        virtual = name in ("StashTranslation", "UnstashTranslation")
                        fields = (0x100, opcode, domain, cache, tag, int(virtual), int(dataless),
                                  int(okay), int(okay), opcode, tag)
                        result.append(f'{channel}_test("{name}", {", ".join(map(str, fields))});')

    for tag in range(1 if level == "none" else 4):
        allow = tag == 0 or tag == 1 and level in ("simplified", "standard")
        # An untagged target can take Prefetch without AWTAGOP. A target without Prefetch
        # takes no AW or W. The hint completes locally.
        result.append(f'aw_test("untagged Prefetch target", 66048, 15, 0, 15, {tag}, 0, 1, '
                      f'{int(allow)}, {int(allow)}, 15, 0);')
        result.append(f'aw_test("no Prefetch target", 131584, 15, 0, 15, {tag}, 0, 1, '
                      f'{int(allow)}, 0, 0, 0);')
    if level in ("simplified", "standard"):
        result += [
            'aw_test("WriteBackFull conversion", 131584, 3, 2, 15, 1, 0, 0, 1, 1, 1, 0);',
            'aw_test("WriteBackFull Update conversion", 131584, 3, 2, 15, 2, 0, 0, 1, 1, 1, 2);',
        ]
    if level == "simplified":
        result += [
            'aw_test("WriteNoSnoopFull conversion", 131584, 1, 0, 15, 1, 0, 0, 1, 1, 0, 0);',
        ]
    result.append('ar_test("ReadExclusive", 131328, 0, 0, 15, 0, 0, 0, 1, 1, 0, 0, 1);')
    result.append('aw_test("WriteExclusive", 131328, 0, 0, 15, 0, 0, 0, 1, 1, 0, 0, 1);')
    if level != "none":
        result.append('ar_test("ReadExclusive Transfer", 131328, 0, 0, 15, 1, 0, 0, 1, 1, 0, 1, 1);')
        result.append('aw_test("WriteExclusive Update", 131328, 0, 0, 15, 2, 0, 0, 1, 1, 0, 2, 1);')
    if level == "standard":
        result.append('aw_test("WriteExclusive Match", 131328, 0, 0, 15, 3, 0, 0, 0, 0, 0, 0, 1);')
    return result


def case_table(calls):
    """The calls as a table the bench walks in one loop: one aw_test and one ar_test call site
    instead of one inlined copy of a task per case keeps the compiled bench small."""
    lines = []
    for n, call in enumerate(calls):
        channel, kind, args = re.fullmatch(r'(aw|ar)_test\("([^"]*)", (.*)\);', call).groups()
        values = [int(v) for v in args.split(", ")]
        values += [0] * (12 - len(values))  # locked defaults to 0
        assert len(values) == 12 and all(0 <= v < 1 << 32 for v in values), call
        packed = ", ".join("32'd%d" % v for v in values)
        lines.append(f'case_write[{n}] = {int(channel == "aw")}; case_kind[{n}] = "{kind}"; '
                     f'case_args[{n}] = {{{packed}}};')
    return "\n    ".join(lines)


def target_model(name, ports):
    p = f"nl_t_{name}_"
    has = lambda field: p + field in ports
    wtag = f"{p}wtag" if has("wtag") else "0"
    wtagop = f"{p}awtagop" if has("awtagop") else "0"
    rtagop = f"{p}artagop" if has("artagop") else "0"
    match = f"{p}btagmatch <= {wtagop} == 3 ? 3 : 0;" if has("btagmatch") else ""
    comp = f"{p}bcomp <= 1;" if has("bcomp") else ""
    cmo = (f"({p}arsnoop == 8 || {p}arsnoop == 9 || {p}arsnoop == 10 || {p}arsnoop == 13)"
           if has("arsnoop") else "1'b0")
    return f"""
  always @(posedge clk_main) if (reset_n) begin
    if ({p}awvalid && {p}awready) begin
      aw_count <= aw_count + 1;
      seen_snoop <= {p}awsnoop;
      seen_tag <= {wtagop};
      {p}bid <= {p}awid;
      {p}bresp <= {p}awlock ? 1 : 0;
      {match}
      {comp}
      if (is_dataless) {p}bvalid <= 1;
    end
    if ({p}wvalid && {p}wready) begin
      w_count <= w_count + 1;
      if ({wtag} !== (expect_write_tag == 0 ? 0 : 7) && check_write_tag)
        $fatal(1, "CHECK_FAIL target WTAG at %s", label);
      if ({p}wlast) {p}bvalid <= 1;
    end
    if ({p}bvalid && {p}bready) {p}bvalid <= 0;
    if ({p}arvalid && {p}arready) begin
      ar_count <= ar_count + 1;
      seen_snoop <= {p}arsnoop;
      seen_tag <= {rtagop};
      {p}rid <= {p}arid;
      {p}rresp <= {p}arlock ? 1 : 0;
      {p}rvalid <= 1;
      {name}_remain <= {cmo} ? 0 : {p}arlen;
    end
    if ({p}rvalid && {p}rready) begin
      if ({name}_remain == 0) {p}rvalid <= 0;
      else {name}_remain <= {name}_remain - 1;
    end
  end
"""


def bench(ports, level):
    port_names = {p["name"] for p in ports}
    derived = {f"nl_t_{name}_rlast": f"({name}_remain == 0)"
               for name in ("mem", "plain", "untagged")}
    declarations, initial, connections = sv_decls(ports, derived=derived)
    models = "".join(target_model(name, port_names) for name in ("mem", "plain", "untagged"))
    awtag = "nl_i_cpu_awtagop = tag;" if level != "none" else ""
    ar_tag = "nl_i_cpu_artagop = tag;" if level != "none" else ""
    wtag = ("nl_i_cpu_wtag = tag == 0 ? 0 : 7; nl_i_cpu_wtagupdate = tag == 2;"
            if level != "none" else "")
    ready = " ".join(f"nl_t_{t}_{ch}ready = 1;" for t in ("mem", "plain", "untagged")
                     for ch in ("aw", "ar", "w"))
    calls = cases(level)
    table = case_table(calls)
    return f"""
`timescale 1ns/1ps
module tb;
  reg clk_main = 0;
  always #5 clk_main = ~clk_main;
  reg [7:0] mem_remain, plain_remain, untagged_remain;
  {declarations}
  nocloom_tag_admission dut ({connections});
  integer aw_count = 0, ar_count = 0, w_count = 0, checked = 0;
  integer seen_snoop, seen_tag, expect_write_tag;
  reg is_dataless, check_write_tag;
  string label;
  // The request matrix, one row per case in issue order (case_table).
  reg case_write [0:{len(calls) - 1}];
  string case_kind [0:{len(calls) - 1}];
  reg [383:0] case_args [0:{len(calls) - 1}];
  integer case_n;
  initial begin : requests
    {table}
  end
  function integer arg(input integer field);
    arg = case_args[case_n][32 * (11 - field) +: 32];
  endfunction
  {models}
  task automatic aw_test(input string kind, input integer address, op, domain, cache, tag,
                         input bit mmu, dataless, okay, forwarded,
                         input integer target_op, target_tag, input bit locked = 0);
    integer old_aw, old_w;
    @(negedge clk_main);
    old_aw = aw_count; old_w = w_count;
    label = $sformatf("%s AW op=%0d domain=%0d cache=%0d tag=%0d", kind, op, domain, cache, tag);
    is_dataless = dataless;
    expect_write_tag = target_tag;
    check_write_tag = address != 66048;
    nl_i_cpu_awaddr = address; nl_i_cpu_awlen = 7; nl_i_cpu_awsize = 3;
    nl_i_cpu_awburst = 1; nl_i_cpu_awcache = cache; nl_i_cpu_awdomain = domain;
    nl_i_cpu_awsnoop = op; nl_i_cpu_awmmuvalid = mmu; nl_i_cpu_awlock = locked;
    {awtag}
    nl_i_cpu_awvalid = 1;
    @(posedge clk_main); while (!nl_i_cpu_awready) @(posedge clk_main);
    @(negedge clk_main); nl_i_cpu_awvalid = 0;
    if (!dataless) begin
      for (integer i = 0; i < 8; i = i + 1) begin
        nl_i_cpu_wdata = i; nl_i_cpu_wstrb = 8'hff; nl_i_cpu_wlast = i == 7;
        {wtag}
        nl_i_cpu_wvalid = 1;
        @(posedge clk_main); while (!nl_i_cpu_wready) @(posedge clk_main);
        @(negedge clk_main); nl_i_cpu_wvalid = 0;
      end
    end
    nl_i_cpu_bready = 1;
    @(posedge clk_main); while (!nl_i_cpu_bvalid) @(posedge clk_main);
    if (nl_i_cpu_bresp !== (okay ? int'(locked) : 2) || aw_count != old_aw + forwarded ||
        w_count != old_w + ((forwarded && !dataless) ? 8 : 0) ||
        (forwarded && (seen_snoop != target_op || seen_tag != target_tag)))
      $fatal(1, "CHECK_FAIL %s B=%0d AW=%0d W=%0d target op=%0d tag=%0d",
             label, nl_i_cpu_bresp, aw_count-old_aw, w_count-old_w, seen_snoop, seen_tag);
    @(negedge clk_main); nl_i_cpu_bready = 0;
    checked = checked + 1;
  endtask
  task automatic ar_test(input string kind, input integer address, op, domain, cache, tag,
                         input bit mmu, cmo, okay, forwarded,
                         input integer target_op, target_tag, input bit locked = 0);
    integer old_ar, n;
    @(negedge clk_main);
    old_ar = ar_count;
    label = $sformatf("%s AR op=%0d domain=%0d cache=%0d tag=%0d", kind, op, domain, cache, tag);
    nl_i_cpu_araddr = address; nl_i_cpu_arlen = 7; nl_i_cpu_arsize = 3;
    nl_i_cpu_arburst = 1; nl_i_cpu_arcache = cache; nl_i_cpu_ardomain = domain;
    nl_i_cpu_arsnoop = op; nl_i_cpu_armmuvalid = mmu; nl_i_cpu_arlock = locked;
    {ar_tag}
    nl_i_cpu_arvalid = 1;
    @(posedge clk_main); while (!nl_i_cpu_arready) @(posedge clk_main);
    @(negedge clk_main); nl_i_cpu_arvalid = 0; nl_i_cpu_rready = 1;
    n = cmo ? 1 : 8;
    for (integer i = 0; i < n; i = i + 1) begin
      @(posedge clk_main); while (!nl_i_cpu_rvalid) @(posedge clk_main);
      if (nl_i_cpu_rresp !== (okay ? int'(locked) : 2) || nl_i_cpu_rlast !== (i == n-1))
        $fatal(1, "CHECK_FAIL %s R=%0d beat=%0d last=%0d", label, nl_i_cpu_rresp, i, nl_i_cpu_rlast);
    end
    if (ar_count != old_ar + forwarded ||
        (forwarded && (seen_snoop != target_op || seen_tag != target_tag)))
      $fatal(1, "CHECK_FAIL %s AR=%0d target op=%0d tag=%0d",
             label, ar_count-old_ar, seen_snoop, seen_tag);
    @(negedge clk_main); nl_i_cpu_rready = 0;
    checked = checked + 1;
  endtask
  initial begin
    reset_n = 0;
    {initial}
    {ready}
    repeat (8) @(negedge clk_main);
    reset_n = 1;
    for (case_n = 0; case_n < {len(calls)}; case_n = case_n + 1)
      if (case_write[case_n])
        aw_test(case_kind[case_n], arg(0), arg(1), arg(2), arg(3), arg(4), arg(5), arg(6), arg(7),
                arg(8), arg(9), arg(10), arg(11));
      else
        ar_test(case_kind[case_n], arg(0), arg(1), arg(2), arg(3), arg(4), arg(5), arg(6), arg(7),
                arg(8), arg(9), arg(10), arg(11));
    if (checked != {len(calls)}) $fatal(1, "CHECK_FAIL incomplete matrix");
    $display("CHECK_PASS ACE5_TAG_ADMISSION {level} %0d", checked);
    $finish;
  end
  initial begin #2000000; $fatal(1, "CHECK_FAIL timeout %s", label); end
endmodule
"""


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True, type=Path)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--level", required=True, choices=LEVELS)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="run-", dir=args.work))
    tags = args.level
    full = dict(full_axi5(), mte=tags, shareable_cache=True)
    plain = dict(shareable=True, write_snoop_width=5, read_snoop_width=4, mte=tags)
    untagged = dict(plain, mte="none", prefetch=True)

    def face(name, axi5, **extra):
        return dict(name=name, clock_domain="main", protocol="ace5_lite", data_width=64,
                    id_width=3, len_width=8, axi5=axi5, **extra)

    def target(name, axi5, address, **extra):
        return face(name, axi5, attributes="amba", mappings=[dict(base=hex(address), size="0x10000")],
                    **extra)

    definition = dict(schema_version=10, name="tag_admission", address_width=32, clock_gating=False,
                      reset_ports=[dict(name="reset_n")],
                      clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n")],
                      initiators=[face("cpu", full, translation_target="mem")],
                      targets=[target("mem", full, 0),
                               target("untagged", untagged, 65536),
                               target("plain", plain, 131072, exclusive="network")], connectivity="all",
                      output=dict(backend="verilog", language="verilog_2001"))
    ports = generate_network(args.cli, work, definition["name"], definition)
    return run_sim(work, args.work / "cache", bench(ports, tags), "CHECK_PASS ACE5_TAG_ADMISSION")


if __name__ == "__main__":
    raise SystemExit(main())
