"""Check member traffic and per-source address coverage at the CLI."""
import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile


def network():
    def port(name, width):
        return dict(name=name, protocol="axi4", clock_domain="main", data_width=width,
                    id_width=4, len_width=8)

    return dict(schema_version=10, name="dram", address_width=32,
                reset_ports=[dict(name="reset_n")],
                clock_domains=[dict(name="main", clock_port="clk", reset_port="reset_n", gated=False)],
                initiators=[dict(port("cpu0", 64), max_outstanding=4),
                            dict(port("cpu1", 32), max_outstanding=2)],
                targets=[dict(port(f"ddr{i}", 64), attributes="amba", id_width=6)
                         for i in range(4)],
                address_stripes=[dict(name="memory", base="0x80000000", size="0x80000000",
                                      stripe_bytes=256, line_bytes=64,
                                      members=[dict(target=f"ddr{i}") for i in range(4)])],
                connectivity="all", output=dict(backend="verilog", language="verilog_2001"))


def loads(cli, work, cfg, name, base, size, counts, burst_bytes=8):
    design = work / (name + ".yaml")
    design.write_text(json.dumps(cfg))
    for direction in ("read", "write"):
        rate = 1000000
        flow = dict(name="traffic", initiator="cpu0", direction=direction, rate="1 M/s",
                    bytes=burst_bytes, alignment=8, addresses=[dict(base=hex(base), size=hex(size))])
        matrix = work / (name + direction + ".yaml")
        matrix.write_text(json.dumps(dict(traffic_version=1, flows=[flow],
                                         targets=[dict(name=t["name"], responses="contiguous")
                                                  for t in cfg["targets"]],
                                         clocks=[dict(clock_domain="main", period_ps=1000)])))
        out = work / (name + direction)
        subprocess.run([cli, "loads", design, "--traffic", matrix, "--out-dir", out], check=True)
        with next(out.glob("*.link_loads.csv")).open() as f:
            rows = list(csv.DictReader(line for line in f if not line.startswith("#")))
        for i, count in enumerate(counts):
            member = f"ddr{i}"
            ports = [row for row in rows if row["word_bytes"] == "8" and (
                (row["link"].endswith(">" + member) and row["side"] == "receiver") or
                (row["link"].startswith("rsp/" + member + ">") and row["side"] == "sender"))]
            assert {row["graph"] for row in ports} == {"request", "response"}, ports
            for row in ports:
                transfers = count
                if burst_bytes > 8:
                    # This burst spans two members. Each receives one 256-byte packet.
                    data = (row["graph"] == "response") == (direction == "read")
                    transfers *= 32 if data else 1
                for bound in ("low", "high"):
                    assert int(row[f"{direction}_transfers_{bound}"]) * (1 if burst_bytes > 8 else sum(counts)) == rate * transfers, row


def coverage(cli, work):
    cfg = network()
    cfg["initiators"][0]["address_width"] = 12
    cfg["address_stripes"][0].update(base="0x0", size="0x1000")
    cfg["address_inputs"] = [dict(name=f"p{i}", width=1, clock_domain="main") for i in range(17)]
    cfg["address_selectors"] = [dict(name=f"s{i}", equals={f"p{i}": 1}) for i in range(17)]
    cfg["targets"].append(dict(name="config0", protocol="axi4", clock_domain="main",
                               data_width=32, len_width=8, attributes="amba", mappings=[
                                   dict(base="0x10000", size="0x1000",
                                        when={f"s{i}": True for i in range(17)})]))
    cfg["connectivity"] = dict(cpu0=[f"ddr{i}" for i in range(4)], cpu1=["config0"])
    for name, size, hole in (("full", "0x1000", False), ("partial", "0x800", True)):
        cfg["address_stripes"][0]["size"] = size
        path = work / (name + ".yaml")
        path.write_text(json.dumps(cfg))
        subprocess.run([cli, "generate", path, "--out-dir", work / name], check=True)
        for kind in ("map", "bundle"):
            product = json.loads(next((work / name).glob(f"*.{kind}.json")).read_text())
            holes = product["definition"]["address_selection_holes"]
            assert holes["cpu0"] == dict(exact=True, possible=hole), holes
            assert holes["cpu1"] == dict(exact=True, possible=True), holes


def exclusive(cli, work):
    cfg = network()
    cfg["initiators"][1]["access"] = "read_only"
    for target in cfg["targets"]:
        target["exclusive"] = "network"
    path = work / "exclusive.yaml"
    path.write_text(json.dumps(cfg))
    out = work / "exclusive"
    subprocess.run([cli, "generate", path, "--address-table", "--c-header", "--out-dir", out],
                   check=True)
    table = json.loads(next(out.glob("*.address_table.json")).read_text())
    with next(out.glob("*.address_table.csv")).open() as f:
        csv_rows = list(csv.DictReader(line for line in f if not line.startswith("#")))
    for source in table["initiators"]:
        name = source["name"]
        mode = {"cpu0": "network", "cpu1": "none"}[name]
        row, = source["windows"]
        assert row["exclusive"] == mode, row
        entry, = [r for r in csv_rows if r["initiator"] == name]
        assert entry["exclusive"] == mode, entry
        header = next(out.glob(f"*.{name}.addresses.h")).read_text()
        comment, = [line for line in header.splitlines() if line.startswith("/* {")]
        assert json.loads(comment[3:-3]) == row


def main():
    cli, parent = sys.argv[1:]
    work = Path(tempfile.mkdtemp(dir=parent))
    cfg = network()
    loads(cli, work, cfg, "odd", 0x80000100, 8, [0, 1, 0, 0])
    loads(cli, work, cfg, "cycle", 0x80000000, 1024, [1, 1, 1, 1])
    loads(cli, work, cfg, "split", 0x80000000, 512, [1, 1, 0, 0], burst_bytes=512)
    cfg["address_stripes"][0]["stripe_bytes"] = 8192
    loads(cli, work, cfg, "large", 0x80001000, 0x40000000, [1, 1, 1, 1])
    loads(cli, work, cfg, "tail", 0x80001000, 0x5000, [1, 2, 2, 0])
    coverage(cli, work)
    exclusive(cli, work)


if __name__ == "__main__":
    main()
