"""Check external components through the CLI: a declared wait changes the dependency file only,
a cycle through it is rejected at its line with its routes and no output directory, and a wrong
declaration is rejected at its line."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile

HEAD = """schema_version: 10
name: bridged
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: cpu, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8}
  - {name: bridge_out, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2,
     len_width: 8}
targets:
  - {name: bridge_in, clock_domain: main, protocol: axi4, data_width: 32, attributes: amba,
     id_width: 4, len_width: 8, mappings: [{base: '0x0', size: '0x10000'}]}
  - {name: mem, clock_domain: main, protocol: axi4, data_width: 32, attributes: amba,
     id_width: 4, len_width: 8, mappings: [{base: '0x10000', size: '0x10000'}]}
connectivity:
  cpu: [bridge_in]
  bridge_out: [mem]
"""
# Both request routes take the link qa to qb.
SHARED = """topology:
  request:
    nodes: [{name: qa}, {name: qb}]
    links: [{from: qa, to: qb}]
    entries: [{endpoint: cpu, node: qa}, {endpoint: bridge_out, node: qa}]
    exits: [{endpoint: bridge_in, node: qb}, {endpoint: mem, node: qb}]
  response:
    nodes: [{name: ra}, {name: rb}]
    links: [{from: ra, to: rb}]
    entries: [{endpoint: bridge_in, node: ra}, {endpoint: mem, node: ra}]
    exits: [{endpoint: cpu, node: rb}, {endpoint: bridge_out, node: rb}]
"""
BRIDGE = """external_components:
  - name: bridge
    initiators: [bridge_out]
    targets: [bridge_in]
    waits:
      - channel: {target: bridge_in, direction: request}
        waits_for: {initiator: bridge_out, direction: request}
"""
# The response wait of the same bridge, and its form with a buffer of whole responses.
RESPONSE = BRIDGE.replace("channel: {target: bridge_in, direction: request}",
                          "channel: {initiator: bridge_out, direction: response}").replace(
    "waits_for: {initiator: bridge_out, direction: request}",
    "waits_for: {target: bridge_in, direction: response}")
BUFFERED = RESPONSE + ("        buffer: {admission: reserve_before_request, "
                       "release: after_awaited_transfer}\n")
TAIL = "output: {backend: verilog, language: verilog_2001}\n"
DECLARED = ("note: target bridge_in request waits for initiator bridge_out request in external "
            "component bridge at external_components[0].waits[0]")
SHARED_LINK = ("note: request output qa -> qb waits for request link qa -> qb in 2 request "
               "routes: bridge_out to mem, cpu to bridge_in")


def run(cli, command, definition, *flags):
    return subprocess.run([cli, command, str(definition), *flags], capture_output=True, text=True,
                          timeout=120, check=False)


def generate(cli, work, name, text, *flags):
    definition = work / (name + ".yaml")
    definition.write_text(text)
    out = work / name
    done = run(cli, "generate", definition, "--out-dir", str(out), *flags)
    assert done.returncode == 0, done.stderr
    return done.stdout, {p.name: p.read_bytes() for p in sorted(out.iterdir())}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True)
    parser.add_argument("--examples", required=True)
    parser.add_argument("--work", required=True)
    args = parser.parse_args()
    root = Path(args.work).resolve()
    root.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="nocloom-external-components-", dir=root))
    dependency = "nocloom_bridged.dependency.json"

    # Separate links: the declaration is in the dependency file and no other file changes.
    plain_out, plain = generate(args.cli, work, "plain", HEAD + TAIL)
    stdout, declared = generate(args.cli, work, "declared", HEAD + BRIDGE + TAIL)
    assert stdout == plain_out and "cycle" not in stdout, stdout
    assert set(plain) == set(declared)
    changed = {name for name in plain if plain[name] != declared[name]}
    assert changed == {dependency}, changed
    assert b"external_components" not in plain[dependency]
    graph = json.loads(declared[dependency])
    assert graph["result"]["status"] == "no_cycle", graph["result"]
    wait = graph["external_components"][0]["waits"][0]
    assert [*wait["edge"], "external_wait", 0] in graph["edges"], wait
    assert generate(args.cli, work, "again", HEAD + BRIDGE + TAIL)[1] == declared

    # A shared link: validate and generate reject the cycle, write nothing, and list notes in
    # cycle order without a "Dependency cycle reported" line.
    shared_yaml = work / "shared.yaml"
    shared_yaml.write_text(HEAD + SHARED + BRIDGE + TAIL)
    wait_line = shared_yaml.read_text().splitlines().index(
        "      - channel: {target: bridge_in, direction: request}") + 1
    expected_head = (
        f"{shared_yaml}:{wait_line}:9: NCL_COMPONENT_WAIT_CYCLE "
        "[external_components[0].waits[0]]: Declared waits and network routes form a cycle"
    )
    for command, flags in (("validate", ()), ("generate", ("--out-dir", str(work / "shared")))):
        failed = run(args.cli, command, shared_yaml, *flags)
        assert failed.returncode == 1 and not failed.stdout, failed
        assert "Dependency cycle reported" not in failed.stderr, failed.stderr
        lines = failed.stderr.splitlines()
        assert lines[0] == expected_head, lines
        assert lines[1] == DECLARED, lines
        assert SHARED_LINK in lines, lines
        assert lines[-1].startswith("note: Fix: "), lines
    assert not (work / "shared").exists()
    # --contributor-limit cuts the listed routes of a wait; 0 lists every route.
    limited = run(args.cli, "validate", shared_yaml, "--contributor-limit", "1")
    assert limited.returncode == 1 and (
        "note: request output qa -> qb waits for request link qa -> qb in 2 request routes: "
        "bridge_out to mem and 1 more"
    ) in limited.stderr.splitlines(), limited.stderr
    unlimited = run(args.cli, "validate", shared_yaml, "--contributor-limit", "0")
    assert unlimited.returncode == 1 and SHARED_LINK in unlimited.stderr.splitlines(), (
        unlimited.stderr
    )
    # --cycle-limit caps the reported component wait sets and counts the omitted ones.
    two_sets = work / "two_sets.yaml"
    two_sets.write_text(
        "schema_version: 10\nname: two_sets\naddress_width: 32\n"
        "reset_ports: [{name: reset_n}]\ntest_ports: [{name: test}]\n"
        "clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]\n"
        "initiators:\n"
        "  - {name: s0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8}\n"
        "  - {name: s1, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8}\n"
        "targets:\n"
        "  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, attributes: amba, "
        "id_width: 4, len_width: 8, mappings: [{base: '0x0', size: '0x1000'}]}\n"
        "  - {name: t1, clock_domain: main, protocol: axi4, data_width: 32, attributes: amba, "
        "id_width: 4, len_width: 8, mappings: [{base: '0x1000', size: '0x1000'}]}\n"
        "connectivity:\n  s0: [t0]\n  s1: [t1]\n"
        "external_components:\n"
        "  - {name: b0, initiators: [s0], targets: [t0], waits: [{channel: {target: t0, direction: request}, "
        "waits_for: {initiator: s0, direction: request}}]}\n"
        "  - {name: b1, initiators: [s1], targets: [t1], waits: [{channel: {target: t1, direction: request}, "
        "waits_for: {initiator: s1, direction: request}}]}\n" + TAIL
    )
    capped = run(args.cli, "validate", two_sets, "--cycle-limit", "1")
    assert capped.returncode == 1, capped
    assert capped.stderr.count("NCL_COMPONENT_WAIT_CYCLE") == 1, capped.stderr
    assert capped.stderr.splitlines()[-1] == "note: and 1 more cycle of declared waits", (
        capped.stderr
    )
    # The same shared routes without the declaration have no cycle.
    stdout, _ = generate(args.cli, work, "routes", HEAD + SHARED + TAIL)
    assert "cycle" not in stdout, stdout
    # A read path on the shared link adds no cycle by itself. With the declaration both validate
    # and generate reject it.
    mixed = SHARED.replace("links: [{from: qa, to: qb}]",
                           "links: [{from: qa, to: qb, read_write: separate}]")
    stdout, _ = generate(args.cli, work, "mixed", HEAD + mixed + TAIL)
    assert "cycle" not in stdout, stdout
    mixed_declared = work / "mixed_declared.yaml"
    mixed_declared.write_text(HEAD + mixed + BRIDGE + TAIL)
    failed = run(args.cli, "generate", mixed_declared, "--out-dir", str(work / "mixed_declared"))
    assert failed.returncode == 1 and not failed.stdout, failed
    assert "NCL_COMPONENT_WAIT_CYCLE [external_components[0].waits[0]]" in failed.stderr, failed
    assert not (work / "mixed_declared").exists()

    # The response wait closes a cycle on the shared response link. A buffer removes that wait.
    response_yaml = work / "response.yaml"
    response_yaml.write_text(HEAD + SHARED + RESPONSE + TAIL)
    failed = run(args.cli, "generate", response_yaml, "--out-dir", str(work / "response"))
    assert failed.returncode == 1 and not failed.stdout, failed
    assert ("note: initiator bridge_out response waits for target bridge_in response in "
            "external component bridge at external_components[0].waits[0]") in failed.stderr, failed
    assert not (work / "response").exists()
    stdout, files = generate(args.cli, work, "buffered", HEAD + SHARED + BUFFERED + TAIL)
    assert "cycle" not in stdout, stdout
    wait = json.loads(files[dependency])["external_components"][0]["waits"][0]
    assert wait["buffer"] == {"admission": "reserve_before_request",
                              "release": "after_awaited_transfer"}, wait
    assert wait["min_bytes"] == 1024, wait
    assert wait["min_write_responses"] == 1, wait
    assert wait["removed"][0] == wait["edge"][0] and wait["removed"][1] != wait["edge"][1], wait
    # A buffer on the request wait is rejected: a target cannot limit what the network delivers.
    refused = work / "refused.yaml"
    refused.write_text(HEAD + BRIDGE + BUFFERED.splitlines()[-1] + "\n" + TAIL)
    failed = run(args.cli, "validate", refused)
    assert failed.returncode == 1 and (
        "NCL_EXTERNAL_COMPONENT [external_components[0].waits[0].buffer]") in failed.stderr, failed

    # The example: a request wait and a buffered response wait, on separate links, no cycle.
    example = Path(args.examples) / "external_bridge.yaml"
    stdout, files = generate(args.cli, work, "example", example.read_text())
    assert "cycle" not in stdout, stdout
    graph = json.loads(files["nocloom_external_bridge.dependency.json"])
    waits = graph["external_components"][0]["waits"]
    assert [("buffer" in w, "min_bytes" in w, "min_write_responses" in w, "removed" in w)
            for w in waits] == [
        (False, False, False, False),
        (True, True, True, True),
    ]
    assert waits[1]["min_bytes"] == 1024, waits[1]
    assert waits[1]["min_write_responses"] == 1, waits[1]
    assert all([*w["edge"], "external_wait", 0] in graph["edges"] for w in waits), waits
    assert all(graph["nodes"][e[0]]["rank"] < graph["nodes"][e[1]]["rank"]
               for e in graph["edges"]), "ranks"

    # A wrong declaration fails at its line, and nothing is written.
    wrong = work / "wrong.yaml"
    wrong.write_text(HEAD + BRIDGE.replace("targets: [bridge_in]", "targets: [rom]") + TAIL)
    line = wrong.read_text().splitlines().index("    targets: [rom]") + 1
    for command, flags in (("validate", ()), ("generate", ("--out-dir", str(work / "wrong")))):
        failed = run(args.cli, command, wrong, *flags)
        assert failed.returncode == 1 and not failed.stdout, failed
        first = failed.stderr.splitlines()[0]
        assert first == (f"{wrong}:{line}:15: NCL_EXTERNAL_COMPONENT "
                         "[external_components[0].targets[0]]: No target rom"), first
    assert not (work / "wrong").exists()
    print("external component CLI checks passed")


if __name__ == "__main__":
    main()
