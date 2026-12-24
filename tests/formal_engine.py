"""Run single-clock safety and reachability tasks from the existing Yosys scripts."""

import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time


def abc_path():
    tool = shutil.which("yosys-abc") or shutil.which("abc")
    if not tool:
        raise RuntimeError("ABC (yosys-abc or abc) is required")
    return tool


def sat_path():
    tool = Path(os.environ.get("NOCLOOM_FORMAL_SAT", "nocloom_formal_sat")).resolve()
    if not tool.is_file() or not os.access(tool, os.X_OK):
        raise RuntimeError(f"Missing executable {tool}. Build nocloom_formal_sat with the "
                           "CaDiCaL library and headers or set NOCLOOM_FORMAL_SAT")
    return tool


def solver_path(name):
    """The SMT solver configured in NOCLOOM_<NAME>, else the one on PATH."""
    configured = os.environ.get("NOCLOOM_" + name.upper())
    tool = configured or shutil.which(name)
    if not tool or not os.path.isfile(tool) or not os.access(tool, os.X_OK):
        raise RuntimeError(f"Missing SMT solver: {name}" + (f" at {configured}" if configured else ""))
    # yosys-smtbmc starts the solver by its name.
    if Path(tool).name != name:
        raise RuntimeError(f"SMT solver {tool} is not named {name}")
    return Path(os.path.abspath(tool))


def config(path, task=None):
    text = path.read_text() if task is None else subprocess.run(
        ["sby", "--dumpcfg", path.name, task], cwd=path.parent, capture_output=True,
        text=True, check=True, timeout=30).stdout
    sections = re.split(r"(?m)^\[(\w+)\]\s*$", text)
    fields = dict(zip(sections[1::2], sections[2::2]))
    options = dict(line.split(None, 1) for line in fields["options"].splitlines() if line.strip())
    unsupported = options.keys() - {"mode", "depth", "timeout", "aigsmt", "vcd", "append",
                                    "make_model"}
    if unsupported:
        raise ValueError(f"Unsupported formal options {unsupported}")
    return fields["script"].strip(), options


def invert_covers(path):
    # AIGER bad states report EN && !A. Invert only A, keeping EN and the
    # original cell name, so each cover has its own named reachability query.
    def invert(match):
        cell = match.group()
        signal, = re.findall(r"connect \\A (.+)", cell)
        wire = f"\\cover_inverse_{match.start()}"
        gate = (f"  wire {wire}\n  cell $not {wire}_gate\n"
                "    parameter \\A_SIGNED 0\n    parameter \\A_WIDTH 1\n"
                f"    parameter \\Y_WIDTH 1\n    connect \\A {signal}\n    connect \\Y {wire}\n  end\n")
        return gate + cell.replace("cell $cover ", "cell $assert ", 1).replace(
            f"connect \\A {signal}", f"connect \\A {wire}", 1)

    data = path.read_text()
    converted, count = re.subn(r"(?ms)^  cell \$cover .*?^  end$", invert, data)
    if not count or count != data.count("cell $cover "):
        raise ValueError("Missing or malformed cover targets")
    path.write_text(converted)
    return count


class Job:
    def __init__(self, path, engine, limit, task=None, *, script=None, mode=None, depth=None):
        if script is None:
            script, options = config(path, task)
            mode = options["mode"]
            depth = int(options.get("depth", 20))
        else:
            options = {}
        if mode not in {"prove", "bmc", "cover"} or not depth or depth < 1:
            raise ValueError("Invalid formal task")
        self.script = script
        self.mode = mode
        self.depth = depth
        self.engine = engine
        self.work = path.parent / (path.stem + ("_" + task if task else ""))
        self.work.mkdir()
        self.start = time.monotonic()
        self.deadline = self.start + min(limit, int(options.get("timeout", limit)))
        self.top, = re.findall(r"\bprep\b.*?-top\s+(\w+)", self.script)
        self.hits = {}
        self.failed = set()
        self.missed = set()
        self.status = "UNKNOWN"
        self.seconds = 0

    def run(self, name, command, allowed=(0,), env=None):
        log = self.work / (name + ".log")
        with log.open("w") as output:
            p = subprocess.run(command, cwd=self.work, stdout=output, stderr=subprocess.STDOUT,
                               timeout=self.deadline - time.monotonic(), env=env)
        if p.returncode not in allowed:
            raise RuntimeError(f"{name} exited with {p.returncode}, see {log}")
        return p.returncode, log.read_text(errors="replace")

    def yosys(self, name, script):
        path = self.work / (name + ".ys")
        path.write_text(script)
        self.run(name, ["yosys", "-Q", "-s", path.name])

    def prepare(self):
        remove = "-assert" if self.mode == "cover" else "-cover"
        # Resolve the input filenames in the directory that owns the task.
        script = self.script + f"""
hierarchy -smtcheck
rename -witness
scc -select; simplemap; select -clear
memory_nordff
async2sync
chformal -assume -early
opt_clean
formalff -setundef -clk2ff -ff2anyinit -hierarchy
chformal -live -fair {remove} -remove
opt_clean
check
setundef -undriven -anyseq
opt -fast
rename -witness
opt_clean
write_rtlil {self.work.name}/prep.il
"""
        (self.work / "prepare.ys").write_text(script)
        with (self.work / "prepare.log").open("w") as out:
            subprocess.run(["yosys", "-Q", "-s", self.work.name + "/prepare.ys"],
                           cwd=self.work.parent, stdout=out, stderr=subprocess.STDOUT,
                           timeout=self.deadline - time.monotonic(), check=True)

    def aig(self):
        count = invert_covers(self.work / "prep.il") if self.mode == "cover" else None
        self.yosys("aig", """read_rtlil prep.il
delete */t:$print
hierarchy -simcheck
formalff -assume
flatten
setundef -undriven -anyseq
setattr -unset keep
delete -output
opt -full
techmap
opt -fast
memory_map -formal
formalff -clk2ff -ff2anyinit
simplemap
dffunmap
aigmap
opt_clean
write_aiger -zinit -symbols -ywmap model.ywa model.aig
write_aiger -ascii -zinit -symbols model.aag
""")
        paths = json.loads((self.work / "model.ywa").read_text())["asserts"]
        self.names = [".".join([self.top, *(s.lstrip("\\") for s in path)]) for path in paths]
        with (self.work / "model.aag").open() as stream:
            header = stream.readline().split()
        if count is not None and (len(self.names) != count or len(set(self.names)) != count):
            raise ValueError("Lost or ambiguous cover identity")
        if not paths or header[4] != "0" or int(header[6]) != len(paths):
            raise ValueError("Missing or inconsistent AIGER properties")

    def sat(self):
        tool = sat_path()
        code, log = self.run("sat", [tool, "model.aag", self.mode, str(self.depth)], (0, 2))
        if code == 2:
            self.failed = {self.names[int(i)] for i in re.findall(r"(?m)^FAIL (\d+)$", log)}
            if not self.failed or self.mode == "cover":
                raise RuntimeError("Missing failure identity")
        elif not log.endswith("COMPLETE\n"):
            raise RuntimeError("Incomplete SAT check")
        for i, step in re.findall(r"(?m)^HIT (\d+) (\d+)$", log):
            self.hits[self.names[int(i)]] = int(step)

    def abc(self, model="model.aig"):
        abc = abc_path()
        command = self.engine
        if self.mode != "prove":
            command += f" -F {self.depth}"
            if self.mode == "cover" and len(self.names) > 1:
                command += " -a"
        _, log = self.run("abc", [abc, "-c", f"read_aiger {model}; {command}"])
        hits = {int(i): int(k) for i, k in re.findall(
            r"Output\s+(\d+)(?:\s+of miter \S+)?\s+was asserted in frame\s+(\d+)\b", log)}
        if (re.search(r"\b(unknown|undecided|error|aborted)\b", log, re.I)
                or any(i >= len(self.names) for i in hits)):
            raise RuntimeError("Invalid ABC result")
        if self.mode != "prove" and any(k >= self.depth for k in hits.values()):
            raise RuntimeError("ABC witness outside the requested depth")
        if self.mode == "cover":
            self.hits = {self.names[i]: k for i, k in hits.items()}
        elif hits:
            self.failed = {self.names[i] for i in hits}
            return
        if self.mode == "prove":
            complete = "Property proved" in log and "asserted in frame" not in log
        else:
            complete = (len(hits) == len(self.names) or
                        f"No output asserted in {self.depth} frames" in log)
        if not complete:
            raise RuntimeError(f"Inconclusive ABC result in {self.work}")

    def smt(self):
        if self.mode == "cover":
            raise ValueError("SMT tasks do not support cover mode")
        solver = self.engine.split()[0]
        program = solver_path(solver)
        env = dict(os.environ, PATH=os.pathsep.join(
            [str(program.parent)] + ([os.environ["PATH"]] if os.environ.get("PATH") else [])))
        driver = shutil.which("yosys-smtbmc")
        if not driver:
            raise RuntimeError("yosys-smtbmc is required")
        raw = self.engine.endswith(" raw")
        transform = ("setattr -unset keep; delete -output" if raw else
                     "memory_map -formal; formalff -setundef -clk2ff -ff2anyinit")
        self.yosys("smt", f"""read_rtlil prep.il
hierarchy -smtcheck
formalff -assume
flatten
{transform}
opt_clean
dffunmap
write_smt2 design.smt2
""")
        with (self.work / "design.smt2").open() as model:
            if not any(line.startswith("; yosys-smt2-assert ") for line in model):
                raise ValueError("Missing SMT assertions")
        for phase in (["base", "step"] if self.mode == "prove" else ["base"]):
            command = [sys.executable, driver, "-s", solver, "--presat",
                       "--noprogress", "-t", str(self.depth)]
            if phase == "step":
                command.append("-i")
            code, log = self.run(phase, [*command, "design.smt2"], (0, 1), env=env)
            statuses = re.findall(r"Status: (\w+)", log)
            if phase == "base" and code == 1 and statuses == ["FAILED"]:
                self.failed = set(re.findall(r"Assert failed in [^:]+: (\w+)", log))
                if self.failed:
                    return
            if code or statuses != ["PASSED"]:
                raise RuntimeError(f"Inconclusive {phase} in {self.work}")

    def solve(self):
        self.prepare()
        if self.engine.startswith(("bitwuzla", "z3")):
            self.smt()
        else:
            self.aig()
            if self.engine == "cadical":
                self.sat()
            else:
                self.abc()
        return self.finish()

    def finish(self):
        if self.mode == "cover":
            self.missed = set(self.names) - self.hits.keys()
        self.status = "FAIL" if self.failed or self.missed else "PASS"
        self.seconds = time.monotonic() - self.start
        (self.work / "status").write_text(self.status + "\n")
        return self

    def events(self):
        lines = [f"{self.engine} {self.status}"]
        lines.extend(f"Assert failed in {self.top}: {n.rsplit('.', 1)[-1]}" for n in self.failed)
        lines.extend(f"Reached cover statement in step {k} at {n}" for n, k in self.hits.items())
        lines.extend(f"Unreached cover statement at {n}" for n in self.missed)
        return "\n".join(lines) + "\n"
