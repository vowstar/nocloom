"""Shared tracked-item formal verification helpers for generated NocLoom RTL.

Supports symbolic item selection via `(* anyconst *)` (a tracked byte in a wide
adapter or pipe, a tracked bit in a wide crossing, or a tracked packet/key in a
target pool), SymbiYosys execution, and proof record emission.
"""

import importlib.util
import os
import re
import subprocess
import sys
import time
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import proof_records as pr  # noqa: E402


def sby_version():
    return pr.tool_version(["sby", "--version"])


def anyconst_decl(name, width):
    if width <= 1:
        return f"(* anyconst *) wire {name};"
    return f"(* anyconst *) wire [{width - 1}:0] {name};"


def mux_select(name, width, idx_expr, items):
    """Build a Verilog-2001 combinational mux selecting items[idx_expr]."""
    assert items, f"empty mux {name}"
    rng = f"[{width - 1}:0] " if width > 1 else ""
    lines = [f"reg {rng}{name};", "always @* begin", f"  {name} = {items[0]};",
             f"  case ({idx_expr})"]
    for i, expr in enumerate(items):
        lines.append(f"    {i}: {name} = {expr};")
    lines += ["    default: ;", "  endcase", "end"]
    return "\n".join(lines)


def legal_input_stability(rst, valid, ready, signals):
    """Environment legality: a stalled input transfer holds valid and its payload."""
    terms = [f"{s} == $past({s})" for s in signals]
    body = " && ".join(terms) if terms else "1'b1"
    return f"if ($past({rst} && {valid} && !{ready})) assume({valid} && ({body}));"


def violated_assertions(log):
    names = set(re.findall(r"Assert failed in \w+: (\w+)", log))
    names |= set(re.findall(r"failed assertion \w+\.(\w+)", log))
    return sorted(names)


def write_and_run_sby(
    task_dir,
    top,
    rtl_text,
    *,
    mode="prove",
    depth=8,
    engine="smtbmc z3",
    timeout=180,
    multiclock=False,
):
    """Write formal.v and task.sby under task_dir, execute sby, and return a result dict."""
    task_dir = Path(task_dir)
    task_dir.mkdir(parents=True, exist_ok=True)
    (task_dir / "formal.v").write_text(rtl_text, encoding="utf-8")
    extra_opts = ""
    if engine.startswith("abc"):
        extra_opts += "aigsmt z3\n"
    if multiclock:
        extra_opts += "multiclock on\n"
    sby_text = (
        f"[options]\nmode {mode}\ndepth {depth}\ntimeout {timeout}\n{extra_opts}"
        f"[engines]\n{engine}\n"
        f"[script]\nread -formal formal.v\nprep -top {top}\n"
        f"[files]\nformal.v\n"
    )
    (task_dir / "task.sby").write_text(sby_text, encoding="utf-8")
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1")
    if importlib.util.find_spec("click") is not None:
        shim = task_dir / "python-shim"
        shim.mkdir(exist_ok=True)
        py_link = shim / "python3"
        if not py_link.exists():
            py_link.symlink_to(sys.executable)
        env["PATH"] = str(shim) + os.pathsep + env.get("PATH", "")
    t0 = time.monotonic()
    try:
        proc = subprocess.run(
            ["sby", "task.sby"],
            cwd=task_dir,
            env=env,
            capture_output=True,
            text=True,
            timeout=timeout + 90,
            check=False,
        )
        log = proc.stdout + proc.stderr
        rc = proc.returncode
    except subprocess.TimeoutExpired as exc:
        log = ((exc.stdout or b"") + (exc.stderr or b"")).decode(errors="replace")
        rc = "timeout"
    except OSError as exc:
        log = str(exc)
        rc = "error"
    elapsed = round(time.monotonic() - t0, 3)
    (task_dir / "run.log").write_text(log, encoding="utf-8")
    status_file = task_dir / "task" / "status"
    words = status_file.read_text(encoding="utf-8").split() if status_file.exists() else []
    status = words[0] if words else "ERROR"
    if rc == "timeout":
        status = "TIMEOUT"
    elif rc == "error" or (status == "PASS" and rc != 0) or (status == "FAIL" and rc != 2):
        status = "ERROR"
    return {
        "status": status,
        "rc": rc,
        "seconds": elapsed,
        "violated": violated_assertions(log),
        "log": str(task_dir / "run.log"),
        "sby_text": sby_text,
    }


def build_proof_inputs(
    *,
    module_text,
    harness_text,
    definition_text,
    repo_root,
    model_paths,
    assumptions,
    mode,
    depth,
    engine,
    timeout,
):
    """Build deterministic proof inputs for one SymbiYosys task."""
    return pr.build_inputs(
        module_text=module_text,
        harness_text=harness_text,
        definition_text=definition_text,
        generator_commit=pr.git_commit(repo_root),
        generator_dirty=pr.git_dirty(repo_root),
        model_files=pr.hash_model_files(model_paths, root=repo_root),
        assumptions=assumptions,
        tool_name="sby",
        tool_ver=sby_version(),
        tool_options={"mode": mode, "depth": depth, "engine": engine, "timeout": timeout},
    )


def make_proof_record(
    *,
    property_name,
    statement=None,
    instance,
    module_text,
    harness_text,
    definition_text,
    repo_root,
    model_paths,
    assumptions,
    mode,
    depth,
    engine,
    timeout,
    run_result,
    depends=(),
    inputs=None,
):
    """Create a validated proof record for one SymbiYosys task result."""
    rec_status = pr.sby_status(run_result["status"])
    bounded = mode != "prove"
    bound = int(depth) if bounded else None
    stmt = statement if statement is not None else pr.extract_assertions(harness_text)
    rec_inputs = inputs if inputs is not None else build_proof_inputs(
        module_text=module_text,
        harness_text=harness_text,
        definition_text=definition_text,
        repo_root=repo_root,
        model_paths=model_paths,
        assumptions=assumptions,
        mode=mode,
        depth=depth,
        engine=engine,
        timeout=timeout,
    )
    return pr.build_record(
        property_name=property_name,
        statement=stmt,
        instance=instance,
        inputs=rec_inputs,
        status=rec_status,
        bounded=bounded,
        engine=engine,
        seconds=run_result["seconds"],
        bound=bound,
        depends=depends,
    )
