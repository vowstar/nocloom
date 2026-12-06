"""Proof input and result records for generated hardware properties.

Every proof run writes a JSON record binding the property assertion text,
instance parameters, all input hashes (generated Verilog module, harness,
definition, generator commit and dirty state, model files, assumptions, tool
name, version and options), result (status, bound, engine, elapsed seconds)
and dependent proof records.

Reuse requires an identical inputs digest, identical property and instance
metadata, identical dependent record digests and a proved result. Rerun the
proof after replacing a solver even if the recorded inputs match.
"""

import hashlib
import json
import re
import subprocess
from pathlib import Path

SCHEMA_NAME = "nocloom.proof_record"
SCHEMA_VERSION = 1
REQUIRED_TOP = ("format", "format_version", "property", "instance", "inputs",
                "result", "depends", "record_sha256")
REQUIRED_INPUTS = ("module_sha256", "harness_sha256", "definition_sha256",
                   "generator_commit", "generator_dirty", "model_files",
                   "assumptions", "assumptions_sha256", "tool", "inputs_sha256")
VALID_STATUSES = ("PROVED", "FAILED", "UNKNOWN", "TIMEOUT", "ERROR")


def sby_status(status):
    """Translate a solver task status to its proof record result."""
    return {"PASS": "PROVED", "FAIL": "FAILED", "UNKNOWN": "UNKNOWN",
            "TIMEOUT": "TIMEOUT"}.get(status, "ERROR")


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def sha256_text(text):
    return sha256_bytes(text.encode("utf-8"))


def sha256_file(path):
    return sha256_bytes(Path(path).read_bytes())


def canonical_json(obj):
    return json.dumps(obj, sort_keys=True, separators=(",", ":"), ensure_ascii=True)


def digest_object(obj):
    return sha256_text(canonical_json(obj))


def git_commit(repo_root):
    """Return HEAD commit hash of repo_root, or 'unknown' outside a git tree."""
    try:
        out = subprocess.check_output(
            ["git", "-C", str(repo_root), "rev-parse", "HEAD"],
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=10,
        ).strip()
        return out or "unknown"
    except (OSError, subprocess.SubprocessError):
        return "unknown"


def git_dirty(repo_root):
    """Return True if repo_root has uncommitted changes, False if clean, None if unknown."""
    try:
        out = subprocess.check_output(
            ["git", "-C", str(repo_root), "status", "--porcelain"],
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=10,
        )
        return bool(out.strip())
    except (OSError, subprocess.SubprocessError):
        return None


def tool_version(command):
    """Return the first output line of a tool version command, or 'unknown'."""
    try:
        out = subprocess.check_output(
            command, stderr=subprocess.STDOUT, text=True, timeout=15
        )
        lines = [line.strip() for line in out.splitlines() if line.strip()]
        return lines[0] if lines else "unknown"
    except (OSError, subprocess.SubprocessError):
        return "unknown"


def hash_model_files(paths, root=None):
    """Return {path_key: sha256} for every model file in deterministic key order."""
    result = {}
    base = Path(root).resolve() if root is not None else None
    for item in paths:
        path = Path(item).resolve()
        key = path.relative_to(base).as_posix() if base and path.is_relative_to(base) else path.name
        result[key] = sha256_file(path)
    return dict(sorted(result.items()))


def extract_assertions(text):
    """Extract SystemVerilog or Verilog assertion statements as canonical statement text."""
    found = []
    pattern = re.compile(r"(?:\b[A-Za-z_]\w*\s*:\s*)?assert(?:\s+property)?\s*\([^;]*\);", re.S)
    for match in pattern.finditer(text):
        found.append(" ".join(match.group(0).split()))
    if not found:
        raise ValueError("harness contains no assert statements")
    return "\n".join(found)


def build_inputs(
    *,
    module_text=None,
    module_sha256=None,
    harness_text=None,
    harness_sha256=None,
    definition_text=None,
    definition_sha256=None,
    generator_commit="unknown",
    generator_dirty=None,
    model_files=None,
    assumptions=(),
    tool_name="sby",
    tool_ver="unknown",
    tool_options=None,
):
    """Build the inputs section and compute its full inputs_sha256 digest."""
    mod_hash = module_sha256 if module_sha256 is not None else sha256_text(module_text or "")
    har_hash = harness_sha256 if harness_sha256 is not None else sha256_text(harness_text or "")
    if definition_sha256 is not None:
        def_hash = definition_sha256
    elif definition_text is not None:
        def_hash = sha256_text(definition_text)
    else:
        def_hash = ""
    dirty = None if generator_dirty is None else bool(generator_dirty)
    models = dict(sorted((model_files or {}).items()))
    assumption_list = [str(a) for a in assumptions]
    tool = {
        "name": str(tool_name),
        "version": str(tool_ver),
        "options": tool_options if tool_options is not None else {},
    }
    body = {
        "module_sha256": mod_hash,
        "harness_sha256": har_hash,
        "definition_sha256": def_hash,
        "generator_commit": str(generator_commit),
        "generator_dirty": dirty,
        "model_files": models,
        "assumptions": assumption_list,
        "assumptions_sha256": digest_object(assumption_list),
        "tool": tool,
    }
    body["inputs_sha256"] = digest_object(body)
    return body


def dependency_ref(record):
    """Compact link to a dependent proof record."""
    return {
        "property": record["property"]["name"],
        "record_sha256": record["record_sha256"],
    }


def _record_body(prop, instance, inputs, result, depends):
    return {
        "format": SCHEMA_NAME,
        "format_version": SCHEMA_VERSION,
        "property": prop,
        "instance": instance,
        "inputs": inputs,
        "result": {
            "status": result["status"],
            "bounded": bool(result["bounded"]),
            "bound": result.get("bound"),
            "engine": str(result["engine"]),
        },
        "depends": depends,
    }


def build_record(
    *,
    property_name,
    statement,
    instance,
    inputs,
    status,
    bounded,
    engine,
    seconds,
    bound=None,
    depends=(),
):
    """Build one self-verifying proof record."""
    if not isinstance(statement, str) or not statement.strip():
        raise ValueError("statement must be a nonempty string")
    if status not in VALID_STATUSES:
        raise ValueError(f"unsupported proof status: {status}")
    if bounded and (bound is None or not isinstance(bound, int) or bound < 0):
        raise ValueError("a bounded proof result needs a nonnegative integer bound")
    if not bounded and bound is not None:
        raise ValueError("an unbounded proof result takes bound=None")
    prop = {
        "name": str(property_name),
        "statement_sha256": sha256_text(statement),
    }
    dep_list = sorted(
        [dependency_ref(d) if "format" in d else dict(d) for d in depends],
        key=lambda x: (x["property"], x["record_sha256"]),
    )
    result = {
        "status": status,
        "bounded": bool(bounded),
        "bound": bound,
        "engine": str(engine),
        "seconds": round(float(seconds), 3),
    }
    record = {
        "format": SCHEMA_NAME,
        "format_version": SCHEMA_VERSION,
        "property": prop,
        "instance": instance,
        "inputs": inputs,
        "result": result,
        "depends": dep_list,
    }
    record["record_sha256"] = digest_object(
        _record_body(prop, instance, inputs, result, dep_list)
    )
    return record


def validate_record(record):
    """Return a list of schema or integrity errors for a single proof record."""
    errors = []
    if not isinstance(record, dict):
        return ["record must be a JSON object"]
    for key in REQUIRED_TOP:
        if key not in record:
            errors.append(f"missing top-level field {key}")
    if errors:
        return errors
    if record["format"] != SCHEMA_NAME or record["format_version"] != SCHEMA_VERSION:
        errors.append("unexpected proof record format or version")
    prop = record["property"]
    if not isinstance(prop, dict) or not prop.get("name") or not prop.get("statement_sha256"):
        errors.append("property must contain name and statement_sha256")
    if not isinstance(record["instance"], dict):
        errors.append("instance must be an object")
    inputs = record["inputs"]
    if not isinstance(inputs, dict):
        errors.append("inputs must be an object")
    else:
        for key in REQUIRED_INPUTS:
            if key not in inputs:
                errors.append(f"missing inputs.{key}")
        if not errors:
            if inputs["generator_dirty"] is not None and not isinstance(
                inputs["generator_dirty"], bool
            ):
                errors.append("inputs.generator_dirty must be boolean or null")
            if inputs["assumptions_sha256"] != digest_object(inputs["assumptions"]):
                errors.append("inputs.assumptions_sha256 mismatch")
            body = {k: v for k, v in inputs.items() if k != "inputs_sha256"}
            if inputs["inputs_sha256"] != digest_object(body):
                errors.append("inputs.inputs_sha256 mismatch")
            tool = inputs["tool"]
            if not isinstance(tool, dict) or not tool.get("name") or "version" not in tool:
                errors.append("inputs.tool must contain name and version")
    res = record["result"]
    if not isinstance(res, dict) or res.get("status") not in VALID_STATUSES:
        errors.append("invalid result.status")
    else:
        if not isinstance(res.get("bounded"), bool):
            errors.append("result.bounded must be boolean")
        elif res["bounded"] and (not isinstance(res.get("bound"), int) or res["bound"] < 0):
            errors.append("bounded result needs nonnegative integer bound")
        elif not res["bounded"] and res.get("bound") is not None:
            errors.append("unbounded result must have bound=None")
        if not res.get("engine"):
            errors.append("result.engine is required")
    deps = record["depends"]
    if not isinstance(deps, list):
        errors.append("depends must be a list")
    else:
        for dep in deps:
            if not isinstance(dep, dict) or not dep.get("property") or not dep.get("record_sha256"):
                errors.append("each depends entry needs property and record_sha256")
    if not errors:
        expected = digest_object(
            _record_body(prop, record["instance"], inputs, res, deps)
        )
        if record["record_sha256"] != expected:
            errors.append("record_sha256 mismatch")
    return errors


def can_reuse(existing, *, property_name, statement, instance, inputs, depends=()):
    """True only when existing is valid, PROVED, and matches every input and dependency."""
    if validate_record(existing):
        return False
    if existing["result"]["status"] != "PROVED":
        return False
    want_prop = {"name": str(property_name), "statement_sha256": sha256_text(statement)}
    want_deps = sorted(
        [dependency_ref(d) if "format" in d else dict(d) for d in depends],
        key=lambda x: (x["property"], x["record_sha256"]),
    )
    return (
        existing["property"] == want_prop
        and existing["instance"] == instance
        and existing["inputs"]["inputs_sha256"] == inputs["inputs_sha256"]
        and existing["inputs"] == inputs
        and existing["depends"] == want_deps
    )


def find_reusable(existing_records, *, property_name, statement, instance, inputs, depends=()):
    """Return the first reusable PROVED record matching all inputs, or None."""
    for rec in existing_records:
        if can_reuse(
            rec,
            property_name=property_name,
            statement=statement,
            instance=instance,
            inputs=inputs,
            depends=depends,
        ):
            return rec
    return None


def write_records(path, records):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    payload = {
        "format": "nocloom.proof_records",
        "format_version": SCHEMA_VERSION,
        "records": list(records),
    }
    path.write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def load_records(path):
    data = json.loads(Path(path).read_text(encoding="utf-8"))
    if isinstance(data, dict) and "records" in data:
        return data["records"]
    if isinstance(data, list):
        return data
    return [data]


def check_record_set(records, required_properties=()):
    """Validate every record, check all dependencies exist and are PROVED, and check coverage."""
    errors = []
    by_digest = {}
    proved_props = set()
    for idx, rec in enumerate(records):
        rec_errors = validate_record(rec)
        if rec_errors:
            for err in rec_errors:
                errors.append(f"record[{idx}]: {err}")
            continue
        by_digest[rec["record_sha256"]] = rec
        if rec["result"]["status"] == "PROVED":
            proved_props.add(rec["property"]["name"])
    for idx, rec in enumerate(records):
        if "depends" not in rec or not isinstance(rec["depends"], list):
            continue
        for dep in rec["depends"]:
            digest = dep.get("record_sha256")
            target = by_digest.get(digest)
            if target is None:
                errors.append(
                    f"record[{idx}] ({rec.get('property', {}).get('name')}): "
                    f"missing dependency {dep.get('property')} ({digest})"
                )
            elif target["property"]["name"] != dep.get("property"):
                errors.append(
                    f"record[{idx}]: dependency name mismatch for {digest}"
                )
            elif target["result"]["status"] != "PROVED":
                errors.append(
                    f"record[{idx}]: dependency {dep.get('property')} is not PROVED"
                )
    for prop in required_properties:
        if prop not in proved_props:
            errors.append(f"missing proved record for claimed property {prop}")
    return errors


def check_current_tree(records, source_root, *, module_hasher=None, check_git=True):
    """Check that every record matches the current source tree and recomputed module hash."""
    root = Path(source_root).resolve()
    cur_commit = git_commit(root) if check_git else None
    cur_dirty = git_dirty(root) if check_git else None
    errors = []
    for idx, rec in enumerate(records):
        if validate_record(rec):
            continue
        inputs = rec["inputs"]
        pname = rec["property"]["name"]
        if check_git and cur_commit != "unknown":
            if inputs["generator_commit"] != cur_commit:
                errors.append(
                    f"record[{idx}] ({pname}): generator_commit {inputs['generator_commit']} "
                    f"differs from current {cur_commit}"
                )
            if inputs["generator_dirty"] != cur_dirty:
                errors.append(
                    f"record[{idx}] ({pname}): generator_dirty {inputs['generator_dirty']} "
                    f"differs from current {cur_dirty}"
                )
        for rel, recorded_sha in inputs["model_files"].items():
            path = root / rel
            if not path.is_file():
                errors.append(f"record[{idx}] ({pname}): model file missing: {rel}")
            else:
                actual = sha256_file(path)
                if actual != recorded_sha:
                    errors.append(
                        f"record[{idx}] ({pname}): model file {rel} hash mismatch "
                        f"(recorded {recorded_sha[:12]}, current {actual[:12]})"
                    )
        if module_hasher is not None:
            recomputed = module_hasher(rec)
            if recomputed is None:
                errors.append(
                    f"record[{idx}] ({pname}): cannot recompute module_sha256 for current tree"
                )
            elif recomputed != inputs["module_sha256"]:
                errors.append(
                    f"record[{idx}] ({pname}): module_sha256 mismatch "
                    f"(recorded {inputs['module_sha256'][:12]}, current {recomputed[:12]})"
                )
    return errors
