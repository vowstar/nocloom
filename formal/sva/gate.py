#!/usr/bin/env python3
"""Require bounded safety and witnessed saturation for every planned checker."""
import argparse
import hashlib
import json
from pathlib import Path


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def named_sha256(paths):
    files = {}
    for path in paths:
        if path.name in files:
            raise ValueError(f"Duplicate proof input name: {path.name}")
        files[path.name] = sha256(path.read_bytes())
    return files


def check(plan_bytes, report):
    plan = json.loads(plan_bytes)
    if plan["format_version"] != 2 or report["format_version"] != 2:
        raise ValueError("Unsupported plan or results format")
    if report["plan_sha256"] != sha256(plan_bytes):
        raise ValueError("Results belong to a different plan")
    if report["input_sha256"] != plan["input_sha256"]:
        raise ValueError("Results used different proof inputs")
    labels = [(case["instance"], label, kind, case["depth"])
              for case in plan["checks"] for kind in ("assertions", "covers") for label in case[kind]]
    checks = {(instance, label): (kind, depth) for instance, label, kind, depth in labels}
    if len(checks) != len(labels):
        raise ValueError("The plan contains duplicate property labels")
    if not checks:
        raise ValueError("The plan contains no properties")
    found, errors = set(), []
    for item in report["properties"]:
        key = item["instance"], item["label"]
        name = ".".join(key)
        if key in found or key not in checks:
            errors.append(f"{name}: duplicate or unexpected result")
            continue
        found.add(key)
        kind, bound = checks[key]
        status = item["status"]
        step = item.get("depth")
        vacuous = item.get("vacuous", False)
        if type(vacuous) is not bool:
            errors.append(f"{name}: invalid vacuity result")
        elif vacuous or status == "vacuous":
            errors.append(f"{name}: property is vacuous")
        elif step is not None and (type(step) is not int or step < 0):
            errors.append(f"{name}: invalid depth")
        elif kind == "covers":
            if status != "covered" or step is None:
                errors.append(f"{name}: required cover has no witness ({status})")
            elif step + 4 > bound:
                errors.append(f"{name}: DEPTH_INSUFFICIENT ({step} + 4 > {bound})")
        elif status != "proven" and not (status == "bounded" and step is not None and step >= bound):
            errors.append(f"{name}: assertion did not pass through depth {bound} ({status})")
    errors += [f"{'.'.join(key)}: missing result" for key in sorted(checks.keys() - found)]
    return errors


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("plan", type=Path)
    parser.add_argument("results", type=Path)
    args = parser.parse_args()
    try:
        errors = check(args.plan.read_bytes(), json.loads(args.results.read_text()))
    except (KeyError, OSError, TypeError, ValueError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")
    if errors:
        parser.exit(1, "\n".join(errors) + "\n")
    print("Safety and cover gate passed")


if __name__ == "__main__":
    main()
