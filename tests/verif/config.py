"""Configuration layer driver: the public CLI against data tables.

Each case file defines CASES, a list of entries:

  name      unique within the file
  text      the input (YAML text), or config: a dict written as JSON
  commands  the CLI commands to run, default ("validate", "generate")
  args      more CLI arguments of every command
  expect    "accept" or "reject"
  code      a diagnostic code the rejection must name (stderr)
  field     the field path on the same diagnostic line
  exit      the exit code of the rejection (any nonzero code when absent)
  stderr    the exact lines of the rejection's stderr, without the source
            location that starts a diagnostic line
  files     accepted generate: the number of artifacts (exactly the bundle's)
  check     accepted generate: a function of (mapping, out_dir, peers) that
            raises AssertionError when the artifacts break the case's
            contract; peers maps every earlier accepted entry to its output
  api       accepted generate: argv of a C++ definition built through the
            Core library (a build-tree tool named by --tool NAME=PATH as
            "{tool:NAME}", its output directory as "{out}"); its artifacts
            must equal the CLI's byte for byte
  mutations accepted generate with check: (label, edit, message) triples; each
            edit changes a copy of the artifacts, and check must then fail
            with exactly that message (negative control of the check)
  same_rtl_as  accepted generate: another entry whose Verilog must be byte
            identical (the map and bundle may differ)
  same_as   accepted generate: another entry whose artifacts must be byte
            identical
  diffs     runs of `diff OTHER INPUT`, each a dict: against (an earlier entry,
            its YAML input or with map=True its generated map), full (pass
            --full), exit (expected exit code), stdout (the exact output, when
            given) and code (a diagnostic the output must name). Every run is
            repeated and must print the same bytes, without a local path.

A rejected generate must leave no output directory. Every accepted generate
also runs a second time from another working directory into another output
directory and must give the same names and bytes. With --other-cxx the CLI
is built again with that compiler (C++ argument evaluation order differs
between compilers) and every accepted generate must give the same bytes
with it; an empty --other-cxx exits 77 (not run, never passed). The second
build seeds its cache from --initial-cache, the tools configure checked. A
second build that fails is a tool error (exit 2) and prints its log tail.

  python3 tests/verif/config.py --cli CLI --work DIR --case FILE [--case FILE]...
         [--group NAME]
         [--other-cxx CXX --source DIR [--initial-cache FILE] [--cmake CMAKE]
          [--generator G] [--define K=V]... [--jobs N]]

Exit code: 0 every entry met its expectation, 1 one did not, 2 a case file
or tool error. results.json lists every entry.
"""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import importlib.util
import json
import re
import subprocess
import sys
import tempfile
import traceback
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from sim_engine import copy_tree  # noqa: E402


def load(path):
    spec = importlib.util.spec_from_file_location("nlv_config_" + Path(path).stem, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def digests(directory):
    return {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted(directory.iterdir())}


def other_cli(a, root):
    """The CLI built again with the other compiler."""
    build = root / "other-build"
    seed = ["-C", a.initial_cache] if a.initial_cache else []
    steps = (("configure", [a.cmake, *seed, "-S", a.source, "-B", str(build), "-G", a.generator,
                            f"-DCMAKE_CXX_COMPILER={a.other_cxx}", "-DCMAKE_BUILD_TYPE=Release",
                            "-DNOCLOOM_BUILD_TESTS=OFF", "-DNOCLOOM_BUILD_EXAMPLES=OFF"] +
              [f"-D{d}" for d in a.define if d.split("=", 1)[1]]),
             ("build", [a.cmake, "--build", str(build), "--target", "nocloom_cli", "-j", a.jobs]))
    for step, argv in steps:
        log = root / f"other-{step}.log"
        with log.open("w") as stream:
            code = subprocess.run(argv, stdout=stream, stderr=subprocess.STDOUT).returncode
        if code:
            tail = "\n".join(log.read_text(errors="replace").splitlines()[-40:])
            raise RuntimeError(f"the second compiler {a.other_cxx} failed to {step} the CLI "
                               f"(exit {code}, {log}):\n{tail}")
    clis = [p for p in build.iterdir() if p.name in ("nocloom", "nocloom.exe")]
    if len(clis) != 1:
        raise RuntimeError("the second compiler did not produce the CLI")
    return str(clis[0])


def run_entry(cli, root, entry, outputs, second_cli=None, tools=None):
    name = entry["name"]
    work = root / name
    work.mkdir(parents=True)
    source = work / "input.yaml"
    source.write_text(entry["text"] if "text" in entry else json.dumps(entry["config"], indent=1) + "\n")
    row = dict(name=name, expect=entry["expect"], commands=[])
    for command in entry.get("commands", ("validate", "generate")):
        argv = [cli, command, str(source)] + list(entry.get("args", ()))
        out = work / "out"
        if command == "generate":
            argv += ["--out-dir", str(out)]
        r = subprocess.run(argv, capture_output=True, text=True, timeout=entry.get("timeout", 120),
                           cwd=work)
        (work / f"{command}.log").write_text(r.stdout + r.stderr)
        row["commands"].append(dict(command=command, exit=r.returncode))
        if entry["expect"] == "reject":
            if r.returncode == 0:
                return row, f"{command} accepted"
            if entry.get("code") and entry["code"] not in r.stderr:
                return row, f"{command} did not name {entry['code']}: {r.stderr[-400:]}"
            if entry.get("field") and not any(entry["code"] in line and f"[{entry['field']}]" in line
                                               for line in r.stderr.splitlines()):
                return row, f"{command} did not name diagnostic field {entry['field']}: {r.stderr[-400:]}"
            if "exit" in entry and r.returncode != entry["exit"]:
                return row, f"{command} exit {r.returncode}, want {entry['exit']}"
            if "stderr" in entry:
                lines = [re.sub(r"^.*:\d+:\d+: (?=NCL_)", "", line)
                         for line in r.stderr.splitlines()]
                if lines != list(entry["stderr"]):
                    return row, f"{command} stderr {lines}, want {list(entry['stderr'])}"
            if command == "generate" and out.exists():
                return row, "rejected generate left an output directory"
            continue
        if r.returncode != 0:
            return row, f"{command} rejected: {r.stderr[-400:]}"
        if command != "generate":
            continue
        bundle = [p for p in out.iterdir() if p.name.endswith(".bundle.json")]
        if len(bundle) != 1:
            return row, f"bundles {[p.name for p in bundle]}"
        manifest = json.loads(bundle[0].read_text())
        listed = {f["path"] for f in manifest["files"]}
        present = {p.name for p in out.iterdir()}
        if listed != present:
            return row, f"bundle lists {sorted(listed)}, directory holds {sorted(present)}"
        top = manifest["top"]
        if bundle[0].name != top + ".bundle.json" or not set(
                manifest["simulation_sources"] + manifest["synthesis_sources"]) <= present:
            return row, f"bundle top {top} or sources do not match the artifacts"
        out_digests = {}
        for f in sorted(present):
            text = (out / f).read_bytes()
            if str(work).encode() in text or str(out).encode() in text:
                return row, f"{f} contains a local path"
            out_digests[f] = hashlib.sha256(text).hexdigest()
        if "files" in entry and len(present) != entry["files"]:
            return row, f"{len(present)} artifacts, want {entry['files']}"
        # Same names and bytes from another working directory and output.
        other = work / "again"
        other.mkdir()
        again = subprocess.run([cli, command, str(source.resolve()), "--out-dir", "elsewhere"]
                               + list(entry.get("args", ())), capture_output=True, text=True,
                               timeout=entry.get("timeout", 120), cwd=other)
        if again.returncode != 0 or out_digests != digests(other / "elsewhere"):
            return row, "second generation differs"
        if second_cli:
            built = subprocess.run([second_cli, command, str(source), "--out-dir",
                                    str(work / "other-compiler")] + list(entry.get("args", ())),
                                   capture_output=True,
                                   text=True, timeout=entry.get("timeout", 120), cwd=work)
            if built.returncode != 0 or out_digests != digests(work / "other-compiler"):
                return row, "the CLI of the other compiler generates other bytes"
            row["other_compiler"] = "same bytes"
        outputs[name] = out_digests
        peers = outputs.get("_dirs", {})
        if isinstance(peers, dict):
            outputs.setdefault("_dirs", {})[name] = out
            peers = outputs["_dirs"]
        mapping = [p for p in out.iterdir() if p.name.endswith(".map.json")]
        if "check" in entry:
            try:
                entry["check"](json.loads(mapping[0].read_text()) if mapping else None, out, peers)
            except AssertionError as error:
                return row, f"check: {error}"
        for label, change, message in entry.get("mutations", ()):
            copy = work / f"mutation-{label}"
            copy_tree(out, copy)
            change(copy)
            changed = [p for p in copy.iterdir() if p.name.endswith(".map.json")]
            try:
                entry["check"](json.loads(changed[0].read_text()) if changed else None, copy, peers)
            except AssertionError as error:
                if str(error) != message:
                    return row, f"mutation {label} failed the check with {error!r}, want {message!r}"
            else:
                return row, f"mutation {label} passed the check"
            row.setdefault("mutations", []).append(dict(label=label, status="CAUGHT"))
        if "api" in entry:
            api = work / "api"
            argv = []
            for part in entry["api"]:
                part = str(part)
                for key, path in (tools or {}).items():
                    part = part.replace("{tool:" + key + "}", path)
                argv.append(part.replace("{out}", str(api)))
            if any("{tool:" in part for part in argv):
                return row, f"api tool missing: {argv}"
            r = subprocess.run(argv, capture_output=True, text=True,
                               timeout=entry.get("timeout", 120), cwd=work)
            (work / "api.log").write_text(r.stdout + r.stderr)
            if r.returncode != 0 or digests(api) != out_digests:
                return row, f"Core API artifacts differ from the CLI's (exit {r.returncode})"
            row["api"] = "same bytes"
        if "same_as" in entry and outputs.get(entry["same_as"]) != outputs[name]:
            return row, f"artifacts differ from {entry['same_as']}"
        if "same_rtl_as" in entry:
            def rtl(d):
                return {k: v for k, v in (d or {}).items() if k.endswith(".v")}
            if not rtl(outputs[name]) or rtl(outputs.get(entry["same_rtl_as"])) != rtl(outputs[name]):
                return row, f"Verilog differs from {entry['same_rtl_as']}"
    for spec in entry.get("diffs", ()):
        error = run_diff(cli, root, work, spec)
        if error:
            return row, f"diff against {spec['against']}: {error}"
        row.setdefault("diffs", []).append(spec["against"])
    return row, None


def run_diff(cli, root, work, spec):
    other = root / spec["against"]
    before = next((other / "out").glob("*.map.json")) if spec.get("map") else other / "input.yaml"
    argv = [cli, "diff", str(before), str(work / "input.yaml")] + (["--full"] if spec.get("full") else [])
    runs = [subprocess.run(argv, capture_output=True, text=True, timeout=120, cwd=work)
            for _ in range(2)]
    r = runs[0]
    if (r.returncode, r.stdout, r.stderr) != (runs[1].returncode, runs[1].stdout, runs[1].stderr):
        return "a second run printed other output"
    if r.returncode != spec["exit"]:
        return f"exit {r.returncode}, want {spec['exit']}: {(r.stdout + r.stderr)[-400:]}"
    if "stdout" in spec and r.stdout != spec["stdout"]:
        return f"printed {r.stdout!r}, want {spec['stdout']!r}"
    if spec.get("code") and spec["code"] not in r.stderr:
        return f"did not name {spec['code']}: {r.stderr[-400:]}"
    if str(root) in r.stdout:
        return "the output holds a local path"
    return None


class _NoPeers:
    """Rejects peer lookups when entries run concurrently."""

    def __getitem__(self, key):
        raise RuntimeError(f"parallel config entry accessed peer {key!r}")

    def get(self, key, default=None):
        raise RuntimeError(f"parallel config entry accessed peer {key!r}")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--cli", required=True)
    p.add_argument("--work", required=True)
    p.add_argument("--case", action="append", required=True)
    p.add_argument("--group", help="run one named group from each case file")
    p.add_argument("--tool", action="append", default=[])
    p.add_argument("--other-cxx")
    p.add_argument("--initial-cache", help="CMake cache script for the second build's tools")
    p.add_argument("--source")
    p.add_argument("--cmake", default="cmake")
    p.add_argument("--generator", default="Ninja")
    p.add_argument("--define", action="append", default=[])
    p.add_argument("--jobs", default="8")
    p.add_argument("--entry-jobs", type=int, default=1,
                   help="independent entries run at once (default: 1)")
    a = p.parse_args()
    if a.entry_jobs < 1:
        p.error("--entry-jobs must be positive")
    if a.other_cxx is not None and not a.other_cxx:
        print("NOT RUN: no second C++ compiler found")
        return 77
    top = Path(a.work).resolve()
    top.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix="run-", dir=top))
    (top / "latest.txt").write_text(str(root) + "\n")
    results = dict(schema=1, layer="config", files=[], work=str(root))
    failed = False
    try:
        second = other_cli(a, root) if a.other_cxx else None
        results["other_cxx"] = a.other_cxx
        cli_path = str(Path(a.cli).resolve())
        tool_map = dict(kv.split("=", 1) for kv in a.tool)
        def record_entry(stem, entry, row, error, entries):
            row["status"] = "FAIL" if error else "PASS"
            if error:
                row["detail"] = error
                print(f"CONFIG FAIL {stem}/{entry['name']}: {error}", flush=True)
            entries.append(row)
            return bool(error)

        def error_row(entry, exc):
            is_dict = isinstance(entry, dict)
            return dict(name=entry.get("name") if is_dict else None,
                        expect=entry.get("expect") if is_dict else None,
                        status="ERROR", detail=str(exc))

        infra_error = None
        for path in a.case:
            module = load(path)
            outputs = {}
            entries = []
            cases = module.CASES if a.group is None else module.CASE_GROUPS[a.group]
            if not cases:
                raise ValueError(f"{path}: no entries selected")
            names = [e["name"] for e in cases]
            if len(names) != len(set(names)):
                raise ValueError(f"{path}: duplicate entry names")
            stem = Path(path).stem
            case_root = root / stem
            if a.entry_jobs > 1:
                if any(k in e for e in cases for k in ("same_as", "same_rtl_as", "diffs")):
                    raise ValueError(f"{path}: --entry-jobs requires independent entries")

                def run_parallel(entry):
                    name = entry.get("name") if isinstance(entry, dict) else None
                    try:
                        row, error = run_entry(cli_path, case_root, entry, {"_dirs": _NoPeers()},
                                               second, tool_map)
                        return name, row, error, None
                    except Exception as error:
                        return name, None, None, (error, traceback.format_exc())

                with ThreadPoolExecutor(max_workers=min(a.entry_jobs, len(cases))) as pool:
                    outcomes = list(pool.map(run_parallel, cases))
                for entry, (entry_name, row, error, infra) in zip(cases, outcomes):
                    if infra is not None:
                        exc, tb = infra
                        entries.append(error_row(entry, exc))
                        if infra_error is None:
                            infra_error = (f"{stem}/{entry_name}", exc, tb)
                        continue
                    failed = record_entry(stem, entry, row, error, entries) or failed
                results["files"].append(dict(case=Path(path).name, entries=entries))
                if infra_error is not None:
                    break
            else:
                try:
                    for entry in cases:
                        row, error = run_entry(cli_path, case_root, entry, outputs, second,
                                               tool_map)
                        failed = record_entry(stem, entry, row, error, entries) or failed
                except Exception as exc:
                    entry_name = entry.get("name") if isinstance(entry, dict) else None
                    entries.append(error_row(entry, exc))
                    results["files"].append(dict(case=Path(path).name, entries=entries))
                    infra_error = (f"{stem}/{entry_name}", exc, traceback.format_exc())
                    break
                results["files"].append(dict(case=Path(path).name, entries=entries))
    except Exception as error:
        results["error"] = traceback.format_exc()
        print(f"CONFIG ERROR {error}")
        code = 2
    else:
        if infra_error is not None:
            where, exc, tb = infra_error
            results["error"] = tb
            print(f"CONFIG ERROR {where}: {exc}", flush=True)
            code = 2
        else:
            code = 1 if failed else 0
    results["exit"] = code
    text = json.dumps(results, indent=1) + "\n"
    (root / "results.json").write_text(text)
    (top / "results.json").write_text(text)
    print("CONFIG", "PASS" if code == 0 else "FAIL",
          sum(len(f["entries"]) for f in results["files"]))
    return code


if __name__ == "__main__":
    sys.exit(main())
