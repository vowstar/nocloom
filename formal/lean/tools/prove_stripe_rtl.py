#!/usr/bin/env python3
"""Lean 4 bv_decide translation validation for striped address regions.

For each striped design, this tool:
  1. Parses the input YAML directly to derive expected region parameters, ordinary windows,
     connectivity and target flow-group destination indices (independent of the generated map).
  2. Generates Verilog-2001 RTL, map JSON and netlist text with the CLI (`--netlist`).
  3. Verifies the printed Verilog byte-for-byte against the netlist via `NetlistCheck`.
  4. Extracts the combinational cones of the covered decoders and proves via `bv_decide`
     (LRAT kernel-checked) plus `GenericNoC.Stripe`:
       - Cut-point equality obligations tying the extracted decode inputs to the initiator
         port/descriptor address (`route_match`) and the framed request packet address
         (`route_target`, anchored via `write_route_address` / `read_route_address`).
       - Source admission decode coverage (`route_match`, with `address_selectors` mode
         inputs universally quantified when present) and exact switch destination selection
         (`route_target`) for every address of the region (including 48-bit spaces) plus
         ordinary mapping preservation and unmapped misses.
       - Lossless transport address restoration and exact compact local address
         `local_address + Stripe.offset N G (addr - base)` on every member outlet port
         (`awaddr`, `araddr`), linked to `Stripe.inverse_left` and `Stripe.inverse_right`.

Proof scope:
  - Covered decoders: initiator admission range match (`route_match` and `address_plane`),
    switch request routing decode (`route_target`), and member outlet local address translation
    (`nl_t_<member>_{awaddr,araddr}`).
  - Not covered by this script: initiator multi-outstanding destination tracker
    (`stripe_destinations`, checked by generation-time decode verification and simulation)
    and packetizer member-group decode (`stripe_groups`, checked by SymbiYosys and simulation).
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

LEAN_SOURCES = (
    "GenericNoC",
    "GenericNoC.lean",
    "NetlistCheck",
    "NetlistCheck.lean",
    "lakefile.lean",
    "lake-manifest.json",
    "lean-toolchain",
)
ALLOWED_AXIOMS = {"propext", "Classical.choice", "Quot.sound"}
BV_ALLOWED_AXIOMS = ALLOWED_AXIOMS | {"Lean.ofReduceBool", "Lean.trustCompiler"}


def copy_tree_rw(src: Path, dst: Path) -> None:
    """Copy a file or directory by reading and writing bytes (portable across filesystems)."""
    if src.is_dir():
        dst.mkdir(parents=True, exist_ok=True)
        for item in sorted(src.iterdir()):
            copy_tree_rw(item, dst / item.name)
    else:
        dst.parent.mkdir(parents=True, exist_ok=True)
        data = src.read_bytes()
        if not dst.exists() or dst.read_bytes() != data:
            dst.write_bytes(data)


def run_cmd(cmd, cwd=None, env=None):
    return subprocess.run(
        [str(c) for c in cmd],
        cwd=cwd,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        check=False,
    )


def _strip_yaml_comment(line: str) -> str:
    in_sq = False
    in_dq = False
    for idx, ch in enumerate(line):
        if ch == "'" and not in_dq:
            in_sq = not in_sq
        elif ch == '"' and not in_sq and (idx == 0 or line[idx - 1] != "\\"):
            in_dq = not in_dq
        elif ch == "#" and not in_sq and not in_dq and (idx == 0 or line[idx - 1].isspace()):
            return line[:idx]
    return line


def _flow_depth_delta(text: str) -> int:
    in_sq = False
    in_dq = False
    depth = 0
    for idx, ch in enumerate(text):
        if ch == "'" and not in_dq:
            in_sq = not in_sq
        elif ch == '"' and not in_sq and (idx == 0 or text[idx - 1] != "\\"):
            in_dq = not in_dq
        elif not in_sq and not in_dq:
            if ch in "{[":
                depth += 1
            elif ch in "}]":
                depth -= 1
    return depth


def _split_top(text: str, sep: str) -> list[str]:
    parts, buf = [], []
    in_sq = False
    in_dq = False
    depth = 0
    for idx, ch in enumerate(text):
        if ch == "'" and not in_dq:
            in_sq = not in_sq
        elif ch == '"' and not in_sq and (idx == 0 or text[idx - 1] != "\\"):
            in_dq = not in_dq
        elif not in_sq and not in_dq:
            if ch in "{[":
                depth += 1
            elif ch in "}]":
                depth -= 1
            elif ch == sep and depth == 0:
                parts.append("".join(buf))
                buf = []
                continue
        buf.append(ch)
    parts.append("".join(buf))
    return parts


def _split_kv(text: str) -> tuple[str, str] | None:
    in_sq = False
    in_dq = False
    depth = 0
    for idx, ch in enumerate(text):
        if ch == "'" and not in_dq:
            in_sq = not in_sq
        elif ch == '"' and not in_sq and (idx == 0 or text[idx - 1] != "\\"):
            in_dq = not in_dq
        elif not in_sq and not in_dq:
            if ch in "{[":
                depth += 1
            elif ch in "}]":
                depth -= 1
            elif ch == ":" and depth == 0 and (idx + 1 == len(text) or text[idx + 1].isspace()):
                return text[:idx].strip(), text[idx + 1:].strip()
    return None


def _parse_scalar_or_flow(raw: str):
    s = raw.strip()
    if not s:
        return ""
    if s[0] == "{" and s[-1] == "}":
        inner = s[1:-1].strip()
        if not inner:
            return {}
        out = {}
        for item in _split_top(inner, ","):
            item = item.strip()
            if not item:
                continue
            kv = _split_kv(item)
            if kv is None:
                raise ValueError(f"invalid flow map entry: {item!r}")
            k, v = kv
            out[str(_parse_scalar_or_flow(k))] = _parse_scalar_or_flow(v)
        return out
    if s[0] == "[" and s[-1] == "]":
        inner = s[1:-1].strip()
        if not inner:
            return []
        return [_parse_scalar_or_flow(x) for x in _split_top(inner, ",") if x.strip()]
    if (s[0] == "'" and s[-1] == "'") or (s[0] == '"' and s[-1] == '"'):
        return s[1:-1]
    if s == "true":
        return True
    if s == "false":
        return False
    if re.fullmatch(r"-?(?:0|[1-9][0-9]*)", s):
        return int(s)
    return s


def parse_yaml(text: str) -> dict:
    """Parse NocLoom strict schema-10 YAML (or JSON) using Python stdlib only."""
    try:
        return json.loads(text)
    except json.JSONDecodeError:
        pass

    # Join lines inside unclosed flow brackets `{...}` / `[...]` while preserving start indent.
    logical: list[tuple[int, str]] = []
    buf_indent = 0
    buf_text = ""
    depth = 0
    for raw in text.splitlines():
        cleaned = _strip_yaml_comment(raw).rstrip()
        if not cleaned.strip():
            continue
        if depth > 0:
            buf_text += " " + cleaned.strip()
            depth += _flow_depth_delta(cleaned)
            if depth <= 0:
                logical.append((buf_indent, buf_text))
                buf_text = ""
                depth = 0
        else:
            indent = len(cleaned) - len(cleaned.lstrip(" "))
            content = cleaned[indent:]
            d = _flow_depth_delta(content)
            if d > 0:
                buf_indent = indent
                buf_text = content
                depth = d
            else:
                logical.append((indent, content))
    if depth != 0:
        raise ValueError("unclosed YAML flow collection")

    def parse_block(pos: int, min_indent: int):
        if pos >= len(logical):
            return None, pos
        indent, content = logical[pos]
        if indent < min_indent:
            return None, pos
        if content == "-" or content.startswith("- "):
            seq = []
            while pos < len(logical):
                ci, cc = logical[pos]
                if ci != indent or not (cc == "-" or cc.startswith("- ")):
                    break
                rest = cc[1:].lstrip(" ")
                pos += 1
                if not rest:
                    val, pos = parse_block(pos, indent + 1)
                    seq.append(val)
                elif rest[0] in "{[":
                    seq.append(_parse_scalar_or_flow(rest))
                else:
                    kv = _split_kv(rest)
                    if kv is not None:
                        k, v = kv
                        entry = {}
                        item_indent = indent + 2
                        if v:
                            entry[str(_parse_scalar_or_flow(k))] = _parse_scalar_or_flow(v)
                        else:
                            sub, pos = parse_block(pos, item_indent + 1)
                            entry[str(_parse_scalar_or_flow(k))] = sub
                        if pos < len(logical) and logical[pos][0] >= item_indent:
                            more, pos = parse_block(pos, logical[pos][0])
                            if isinstance(more, dict):
                                entry.update(more)
                        seq.append(entry)
                    else:
                        seq.append(_parse_scalar_or_flow(rest))
            return seq, pos

        mapping = {}
        while pos < len(logical):
            ci, cc = logical[pos]
            if ci != indent or cc.startswith("- "):
                break
            kv = _split_kv(cc)
            if kv is None:
                raise ValueError(f"expected mapping entry at {cc!r}")
            k, v = kv
            pos += 1
            if v:
                mapping[str(_parse_scalar_or_flow(k))] = _parse_scalar_or_flow(v)
            else:
                sub, pos = parse_block(pos, indent + 1)
                mapping[str(_parse_scalar_or_flow(k))] = sub
        return mapping, pos

    parsed, _ = parse_block(0, 0)
    if not isinstance(parsed, dict):
        raise ValueError("YAML root must be a mapping")
    return parsed


def num(val) -> int:
    return int(val, 0) if isinstance(val, str) else int(val)


def derive_spec_from_yaml(yaml_text: str) -> dict:
    """Derive expected stripe regions, ordinary windows and target flow-group tables
    directly from the YAML definition without trusting generated map metadata.
    """
    cfg = parse_yaml(yaml_text)
    addr_w = int(cfg["address_width"])
    targets = sorted(cfg["targets"], key=lambda t: t["name"])
    target_flows = {t["name"]: int(t.get("flows", 1)) for t in targets}

    # Plan flow_group ordering: lexicographic target order, then flow index 0..flows-1.
    flow_group: dict[tuple[str, int], int] = {}
    cursor = 0
    for t in targets:
        for f in range(target_flows[t["name"]]):
            flow_group[(t["name"], f)] = cursor
            cursor += 1

    # Per-source reachability from YAML connectivity.
    all_pairs = set(flow_group.keys())
    conn = cfg.get("connectivity", "all")
    src_reached: dict[str, set[tuple[str, int]]] = {}
    for init in cfg["initiators"]:
        sname = init["name"]
        if conn == "all":
            src_reached[sname] = set(all_pairs)
        elif isinstance(conn, dict):
            row = conn.get(sname, [])
            if row == "all":
                src_reached[sname] = set(all_pairs)
            elif isinstance(row, dict) and "all_except" in row:
                excl = set(row["all_except"])
                src_reached[sname] = {p for p in all_pairs if p[0] not in excl}
            elif isinstance(row, list):
                reached = set()
                for entry in row:
                    if isinstance(entry, str):
                        for f in range(target_flows[entry]):
                            reached.add((entry, f))
                    elif isinstance(entry, dict):
                        tname = entry["target"]
                        if "target_path" in entry:
                            reached.add((tname, int(entry["target_path"])))
                        else:
                            for f in range(target_flows[tname]):
                                reached.add((tname, f))
                src_reached[sname] = reached
            else:
                raise AssertionError(f"unsupported connectivity row for {sname}: {row!r}")
        else:
            raise AssertionError(f"unsupported connectivity form: {conn!r}")

    stripes = []
    for r in cfg.get("address_stripes", []):
        base = num(r["base"])
        size = num(r["size"])
        members = []
        for idx, mem in enumerate(r["members"]):
            members.append({
                "target": mem["target"],
                "flow": int(mem.get("flow", 0)),
                "local": num(mem.get("local_address", 0)),
                "index": idx,
            })
        stripes.append({
            "name": r["name"],
            "base": base,
            "end": base + size,
            "size": size,
            "stripe_bytes": int(r["stripe_bytes"]),
            "members": members,
        })

    ordinary_windows = []
    for t in targets:
        for m in t.get("mappings", []):
            base = num(m["base"])
            size = num(m["size"])
            ordinary_windows.append({
                "target": t["name"],
                "flow": int(m.get("flow", 0)),
                "base": base,
                "end": base + size,
                "when": m.get("when", {}),
            })

    return {
        "net_name": cfg["name"],
        "addr_w": addr_w,
        "initiators": {i["name"]: i for i in cfg["initiators"]},
        "flow_group": flow_group,
        "src_reached": src_reached,
        "stripes": stripes,
        "ordinary_windows": ordinary_windows,
        "has_selectors": bool(cfg.get("address_selectors")),
    }


def build_lean_env(lean_src: Path, work: Path):
    """Build GenericNoC.Stripe and NetlistCheck in an isolated work copy."""
    for tool in ("lean", "lake"):
        if shutil.which(tool) is None:
            raise RuntimeError(f"{tool} is not on PATH")
    pinned = (lean_src / "lean-toolchain").read_text(encoding="utf-8").strip().rsplit(":v", 1)[-1]
    ver = run_cmd(["lean", "--version"]).stdout
    if f"version {pinned}," not in ver:
        raise RuntimeError(f"lean is not pinned {pinned}: {ver.strip()}")

    root = work / "lean_pkg"
    root.mkdir(parents=True, exist_ok=True)
    for name in LEAN_SOURCES:
        copy_tree_rw(lean_src / name, root / name)

    t0 = time.monotonic()
    res = run_cmd(["lake", "build", "GenericNoC.Stripe", "NetlistCheck", "netlist_check"], cwd=root)
    if res.returncode != 0:
        raise RuntimeError(f"lake build failed:\n{res.stdout}")
    print(f"PASS lake build GenericNoC.Stripe + netlist_check ({time.monotonic() - t0:.1f}s)")
    return root, root / ".lake" / "build" / "bin" / "netlist_check"


class Netlist:
    def __init__(self, path: Path):
        self.ports = []
        self.values = []
        self.drivers = {}
        self.consumers: dict[int, list[int]] = {}
        for raw in path.read_text(encoding="utf-8").splitlines():
            if not raw or raw.startswith("#"):
                continue
            p = raw.split()
            kind = p[0]
            if kind == "port":
                self.ports.append((p[1], int(p[2]), p[3]))
            elif kind == "value":
                vid = len(self.values)
                w, op, args = int(p[1]), p[2], p[3:]
                self.values.append((w, op, args))
                for child in self._arg_vids(op, args):
                    self.consumers.setdefault(child, []).append(vid)
            elif kind == "driver":
                self.drivers[self.ports[int(p[1])][2]] = int(p[2])

    @staticmethod
    def _arg_vids(op: str, args: list[str]) -> list[int]:
        if op in ("constant", "input", "state", "clock_gate"):
            return []
        if op in ("slice", "zero_extend", "bit_not", "keep"):
            return [int(args[0])]
        if op == "select":
            return [int(a) for a in args]
        return [int(a) for a in args[:2]]

    def const_val(self, vid: int) -> int:
        _, op, args = self.values[vid]
        if op != "constant":
            raise ValueError(f"value {vid} is {op}, expected constant")
        return int(args[0])


def lean_expr_for(nl: Netlist, vid: int) -> str:
    w, op, args = nl.values[vid]
    if op == "constant":
        return f"({int(args[0])}#{w} : BitVec {w})"
    if op == "zero_extend":
        return f"BitVec.zeroExtend {w} v{args[0]}"
    if op == "unsigned_less":
        return f"(if v{args[0]} < v{args[1]} then (1#1 : BitVec 1) else (0#1 : BitVec 1))"
    if op == "equal":
        return f"(if v{args[0]} == v{args[1]} then (1#1 : BitVec 1) else (0#1 : BitVec 1))"
    if op == "bit_not":
        return f"(~~~v{args[0]})"
    if op == "bit_and":
        return f"(v{args[0]} &&& v{args[1]})"
    if op == "bit_or":
        return f"(v{args[0]} ||| v{args[1]})"
    if op == "bit_xor":
        return f"(v{args[0]} ^^^ v{args[1]})"
    if op == "keep":
        return f"v{args[0]}"
    if op == "subtract":
        return f"(v{args[0]} - v{args[1]})"
    if op == "select":
        return f"(if v{args[0]} == (1#1 : BitVec 1) then v{args[1]} else v{args[2]})"
    if op == "slice":
        off = nl.const_val(int(args[1]))
        return f"(v{args[0]}.extractLsb' {off} {w})"
    if op == "concat":
        return f"(v{args[0]} ++ v{args[1]})"
    raise ValueError(f"unexpected netlist op {op} at v{vid}")


def extract_cone_at(nl: Netlist, root_vid: int, stop_vids: set[int]):
    """Extract combinational cone from root_vid stopping at stop_vids or input/state leaves."""
    visited = set()
    order = []
    hit_stops = set()
    extra_leaves = []

    def dfs(v: int):
        if v in visited:
            return
        visited.add(v)
        if v in stop_vids:
            hit_stops.add(v)
            return
        w, op, args = nl.values[v]
        if op == "constant":
            order.append(v)
            return
        if op in ("input", "state", "clock_gate"):
            extra_leaves.append((v, w, op, args))
            return
        for child in nl._arg_vids(op, args):
            dfs(child)
        order.append(v)

    dfs(root_vid)
    return order, hit_stops, extra_leaves


def find_match_address_cut(nl: Netlist, match_vid: int, transport_w: int,
                           plane_vid: int | None) -> int:
    """Locate the unique un-planed address wire feeding route_match.

    With address_selectors (`plane_vid` present), route_match inspects `bit_or(unplaned,
    concat(plane_vid, 0))` (possibly zero-extended), so the cut sits at `unplaned` while keeping
    `plane_vid` and its mode inputs inside the extracted cone.
    """
    visited = set()
    candidates = []

    def is_plane_shift(v: int) -> bool:
        _, op, args = nl.values[v]
        if op == "zero_extend":
            return is_plane_shift(int(args[0]))
        if op == "concat":
            hi_v, lo_v = int(args[0]), int(args[1])
            lo_op, lo_args = nl.values[lo_v][1], nl.values[lo_v][2]
            return hi_v == plane_vid and lo_op == "constant" and int(lo_args[0]) == 0
        return False

    def dfs(v: int):
        if v in visited:
            return
        visited.add(v)
        w, op, args = nl.values[v]
        if plane_vid is not None and op == "bit_or" and is_plane_shift(int(args[1])):
            candidates.append(int(args[0]))
            return
        if plane_vid is None and w == transport_w and (
            op in ("input", "state", "clock_gate", "select", "concat", "zero_extend")
            or (op == "bit_or" and nl.values[int(args[1])][1] == "constant"
                and int(nl.values[int(args[1])][2][0]) == 0)
        ):
            candidates.append(v)
            return
        for child in nl._arg_vids(op, args):
            dfs(child)

    dfs(match_vid)
    uniq = sorted(set(candidates))
    if len(uniq) != 1:
        raise AssertionError(
            f"expected 1 un-planed address cut in route_match v{match_vid}, found {uniq}"
        )
    return uniq[0]


def extract_outlet_cone(nl: Netlist, port_name: str, transport_w: int):
    """Extract the full combinational cone driving an outlet address port down to its state leaves.

    Also locates the restored transport global address node(s) (width == transport_w) fed by the
    transported address state register(s), checking both lossless restoration and local translation.
    """
    root_vid = nl.drivers[port_name]
    visited = set()
    order = []
    state_leaves = []
    restored_nodes = []

    def dfs(v: int):
        if v in visited:
            return
        visited.add(v)
        w, op, args = nl.values[v]
        if op in ("state", "input", "clock_gate"):
            state_leaves.append((v, w, op))
            return
        if op == "constant":
            order.append(v)
            return
        for child in nl._arg_vids(op, args):
            dfs(child)
        order.append(v)
        if w == transport_w and op == "concat":
            hi_v, lo_v = int(args[0]), int(args[1])
            if nl.values[hi_v][1] == "constant" and nl.values[lo_v][1] == "state":
                restored_nodes.append((v, lo_v, nl.values[lo_v][0]))

    dfs(root_vid)
    if not restored_nodes:
        for v, w, _ in state_leaves:
            if w == transport_w:
                restored_nodes.append((v, v, w))
    if not restored_nodes:
        raise AssertionError(f"could not locate restored global address node in {port_name}")
    return root_vid, nl.values[root_vid][0], order, state_leaves, restored_nodes


def emit_cone_fn(fn_name: str, arg_decls: str, ret_w: int, nl: Netlist,
                 root_vid: int, order: list[int], substitutions: dict[int, str]) -> str:
    lines = [f"def {fn_name} {arg_decls} : BitVec {ret_w} :="]
    for vid, expr in substitutions.items():
        w = nl.values[vid][0]
        lines.append(f"  let v{vid} : BitVec {w} := {expr}")
    for vid in order:
        if vid in substitutions:
            continue
        w = nl.values[vid][0]
        lines.append(f"  let v{vid} : BitVec {w} := {lean_expr_for(nl, vid)}")
    lines.append(f"  v{root_vid}")
    return "\n".join(lines)


def emit_expected_dest_fn(fn_name: str, k: int, dest_w: int, dests: list[int]) -> str:
    lines = [f"def {fn_name} (h : BitVec {k}) : BitVec {dest_w} :="]
    for idx, d in enumerate(dests[:-1]):
        lines.append(f"  if h == ({idx}#{k} : BitVec {k}) then ({d}#{dest_w} : BitVec {dest_w}) else")
    lines.append(f"  ({dests[-1]}#{dest_w} : BitVec {dest_w})")
    return "\n".join(lines)


def prove_design(cli: str, netlist_check: Path, lean_root: Path, work: Path,
                 name: str, yaml_text: str, sat_solver: str | None) -> list[str]:
    """Generate RTL+netlist, run NetlistCheck, emit Lean bv_decide proof and check it."""
    spec = derive_spec_from_yaml(yaml_text)
    addr_w = spec["addr_w"]
    stripes = spec["stripes"]
    ordinary_windows = spec["ordinary_windows"]
    flow_group = spec["flow_group"]
    src_reached = spec["src_reached"]
    if not stripes:
        raise AssertionError(f"no stripes in YAML for {name}")

    case_dir = Path(tempfile.mkdtemp(prefix=f"{name}_", dir=work))
    yml = case_dir / f"{name}.yaml"
    out = case_dir / "out"
    yml.write_text(yaml_text, encoding="utf-8")

    gen = run_cmd([cli, "generate", str(yml), "--netlist", "--out-dir", str(out)])
    if gen.returncode != 0:
        raise AssertionError(f"generate failed for {name}:\n{gen.stdout}")

    top = f"nocloom_{spec['net_name']}"
    rtl_path = out / f"{top}.v"
    nl_path = out / f"{top}.netlist.txt"
    map_path = out / f"{top}.map.json"

    # Step 1: Link printed Verilog byte-for-byte to netlist via NetlistCheck.
    nc = run_cmd([str(netlist_check), str(rtl_path), str(nl_path)])
    if nc.returncode != 0:
        raise AssertionError(f"NetlistCheck failed for {name}:\n{nc.stdout}")

    nl = Netlist(nl_path)
    mdata = json.loads(map_path.read_text(encoding="utf-8"))
    formal_sources = mdata["network"]["formal"]["sources"]

    # Determine transport address width (includes mode plane bits when address_selectors exist).
    transport_w = addr_w
    for adm in mdata["network"]["admission"]:
        for direction in ("write", "read"):
            pk = f"{direction}_address_plane"
            if pk in adm:
                pvid = int(adm[pk].split("/")[1])
                transport_w = max(transport_w, addr_w + nl.values[pvid][0])

    lean_parts = [
        "import Std.Tactic.BVDecide",
        "import GenericNoC.Stripe",
        "set_option linter.unusedVariables false",
    ]
    if sat_solver:
        escaped = sat_solver.replace("\\", "\\\\").replace('"', '\\"')
        lean_parts.append(f'set_option sat.solver "{escaped}"')
    lean_parts.append(f"namespace StripeProof_{name}")
    proved_theorems = []

    # Step 2: Source decode coverage, cut-point equality obligations and member selection proofs.
    for adm in mdata["network"]["admission"]:
        src = adm["source"]
        reached = src_reached[src]
        fsrc = formal_sources.get(src, {})
        for direction in ("write", "read"):
            mk_key = f"{direction}_route_match"
            tk_key = f"{direction}_route_target"
            ak_key = f"{direction}_route_address"
            pk_key = f"{direction}_address_plane"
            if mk_key not in adm or tk_key not in adm:
                continue
            if ak_key not in adm:
                raise AssertionError(f"{name}/{src}/{direction}: missing {ak_key} anchor in map")
            match_vid = int(adm[mk_key].split("/")[1])
            target_vid = int(adm[tk_key].split("/")[1])
            pkt_addr_vid = int(adm[ak_key].split("/")[1])
            plane_vid = int(adm[pk_key].split("/")[1]) if pk_key in adm else None
            plane_w = nl.values[plane_vid][0] if plane_vid is not None else 0
            dir_tw = addr_w + plane_w
            dest_w = nl.values[target_vid][0]

            # Cut point 1: route_target must read ONLY pkt_addr_vid, and pkt_addr_vid must also
            # feed the framed request packet (slices outside route_target).
            t_order, t_stops, t_extra = extract_cone_at(nl, target_vid, {pkt_addr_vid})
            if t_extra or t_stops != {pkt_addr_vid}:
                raise AssertionError(
                    f"{name}/{src}/{direction}: route_target cone did not terminate solely at "
                    f"request packet address v{pkt_addr_vid}: stops={t_stops}, extra={t_extra}"
                )
            t_cone_set = set(t_order) | {target_vid}
            pkt_external = [c for c in nl.consumers.get(pkt_addr_vid, []) if c not in t_cone_set]
            if not pkt_external:
                raise AssertionError(
                    f"{name}/{src}/{direction}: request packet address v{pkt_addr_vid} has no "
                    f"consumers outside route_target"
                )
            # Emit cut-point equality obligation for route_target: when pkt_addr_vid is a masked
            # or kept wrapper (`bit_or(raw, 0)` or `keep(raw)`), prove `pkt_addr_vid = raw`.
            p_w, p_op, p_args = nl.values[pkt_addr_vid]
            if p_w != dir_tw:
                raise AssertionError(
                    f"{name}/{src}/{direction}: route_address width {p_w} != {dir_tw}"
                )
            cut_pkt_thm = f"cut_eq_pkt_addr_{src}_{direction}"
            if (p_op == "bit_or" and nl.values[int(p_args[1])][1] == "constant"
                    and int(nl.values[int(p_args[1])][2][0]) == 0):
                raw_vid = int(p_args[0])
                raw_order, _, _ = extract_cone_at(nl, pkt_addr_vid, {raw_vid})
                cut_pkt_fn = f"{src}_{direction}_pkt_cut"
                lean_parts.append(
                    emit_cone_fn(cut_pkt_fn, f"(pkt_addr : BitVec {dir_tw})", dir_tw, nl,
                                 pkt_addr_vid, raw_order, {raw_vid: "pkt_addr"})
                )
                lean_parts.append(f"""theorem {cut_pkt_thm} (pkt_addr : BitVec {dir_tw}) :
    {cut_pkt_fn} pkt_addr = pkt_addr := by
  unfold {cut_pkt_fn}
  bv_decide""")
            else:
                lean_parts.append(f"""theorem {cut_pkt_thm} (pkt_addr : BitVec {dir_tw}) :
    pkt_addr = pkt_addr := rfl""")
            proved_theorems.append(cut_pkt_thm)

            # Cut point 2: locate un-planed address wire of route_match and prove its equality
            # to the initiator port address (fresh request) and descriptor address (active burst).
            m_addr_vid = find_match_address_cut(nl, match_vid, dir_tw, plane_vid)
            m_order, m_stops, m_extra = extract_cone_at(nl, match_vid, {m_addr_vid})
            if m_stops != {m_addr_vid}:
                raise AssertionError(
                    f"{name}/{src}/{direction}: route_match did not cut at v{m_addr_vid}"
                )
            mode_leaves = [(v, w, op) for (v, w, op, _) in m_extra]
            if plane_vid is None and mode_leaves:
                raise AssertionError(
                    f"{name}/{src}/{direction}: unexpected extra leaves in route_match: {mode_leaves}"
                )
            # Extract m_addr_vid itself down to input/state leaves for the cut-point obligation.
            mc_order, _, mc_leaves = extract_cone_at(nl, m_addr_vid, set())
            expected_port = f"nl_i_{src}_{'awaddr' if direction == 'write' else 'araddr'}"
            port_vids = [
                (v, w) for (v, w, op, args) in mc_leaves
                if op == "input" and nl.ports[int(args[0])][2] == expected_port
            ]
            if len(port_vids) != 1:
                raise AssertionError(
                    f"{name}/{src}/{direction}: expected port {expected_port} in route_match "
                    f"address cut v{m_addr_vid}, found leaves {mc_leaves}"
                )
            port_vid, port_w = port_vids[0]
            desc_key = f"{direction}_desc_addr"
            state_key = f"{direction}_state"
            desc_vid = int(fsrc[desc_key].split("/")[1]) if desc_key in fsrc else None
            state_vid = int(fsrc[state_key].split("/")[1]) if state_key in fsrc else None

            mc_arg_list = []
            mc_subs = {}
            ctrl_1bit = []
            pipe_regs = []
            has_desc = False
            has_state = False
            for v, w, op, _ in mc_leaves:
                if v == port_vid:
                    mc_arg_list.append(f"(port_addr : BitVec {w})")
                    mc_subs[v] = "port_addr"
                elif desc_vid is not None and v == desc_vid:
                    mc_arg_list.append(f"(desc_addr : BitVec {w})")
                    mc_subs[v] = "desc_addr"
                    has_desc = True
                elif state_vid is not None and v == state_vid:
                    mc_arg_list.append(f"(state : BitVec {w})")
                    mc_subs[v] = "state"
                    has_state = True
                else:
                    mc_arg_list.append(f"(lf{v} : BitVec {w})")
                    mc_subs[v] = f"lf{v}"
                    if w == 1:
                        ctrl_1bit.append((v, w))
                    elif w == port_w:
                        pipe_regs.append((v, w))
            mc_fn = f"{src}_{direction}_match_cut"
            mc_args_decl = " ".join(mc_arg_list)
            mc_args_call = " ".join(mc_subs[v] for (v, _, _, _) in mc_leaves)
            lean_parts.append(
                emit_cone_fn(mc_fn, mc_args_decl, dir_tw, nl, m_addr_vid, mc_order, mc_subs)
            )
            fresh_hyps = []
            if has_state:
                sw = nl.values[state_vid][0]
                fresh_hyps.append(f"(hidle : state = (0#{sw} : BitVec {sw}))")
            for cv, cw in ctrl_1bit:
                fresh_hyps.append(f"(hpipe{cv} : lf{cv} = (0#{cw} : BitVec {cw}))")
            fresh_hyp_str = ("\n    " + "\n    ".join(fresh_hyps)) if fresh_hyps else ""
            cut_match_fresh = f"cut_eq_match_port_{src}_{direction}"
            lean_parts.append(f"""theorem {cut_match_fresh} {mc_args_decl}{fresh_hyp_str} :
    {mc_fn} {mc_args_call} = BitVec.zeroExtend {dir_tw} port_addr := by
  unfold {mc_fn}
  bv_decide""")
            proved_theorems.append(cut_match_fresh)

            if has_desc and has_state:
                sw = nl.values[state_vid][0]
                dw = nl.values[desc_vid][0]
                cut_match_desc = f"cut_eq_match_desc_{src}_{direction}"
                lean_parts.append(f"""theorem {cut_match_desc} {mc_args_decl}
    (hbusy : state ≠ (0#{sw} : BitVec {sw})) :
    {mc_fn} {mc_args_call} = BitVec.zeroExtend {dir_tw} desc_addr := by
  unfold {mc_fn}
  bv_decide""")
                proved_theorems.append(cut_match_desc)

            # Build universally quantified mode variables for route_match / plane_now.
            mode_decls = " ".join(f"(mode{v} : BitVec {w})" for (v, w, _) in mode_leaves)
            mode_calls = " ".join(f"mode{v}" for (v, _, _) in mode_leaves)
            m_arg_decl = f"(addr : BitVec {addr_w})" + (f" {mode_decls}" if mode_decls else "")
            m_call = f"addr {mode_calls}".strip()
            m_subs = {
                m_addr_vid: (f"BitVec.zeroExtend {dir_tw} addr" if dir_tw > addr_w else "addr")
            }
            for v, _, _ in mode_leaves:
                m_subs[v] = f"mode{v}"

            m_fn = f"{src}_{direction}_match"
            t_fn = f"{src}_{direction}_target"
            lean_parts.append(
                emit_cone_fn(m_fn, m_arg_decl, 1, nl, match_vid, m_order, m_subs)
            )
            lean_parts.append(
                emit_cone_fn(t_fn, f"(taddr : BitVec {dir_tw})", dest_w, nl, target_vid, t_order,
                             {pkt_addr_vid: "taddr"})
            )

            p_fn = None
            latch_hyp = ""
            latch_pass = ""
            if plane_vid is not None:
                p_order, _, _ = extract_cone_at(nl, plane_vid, {m_addr_vid} | {v for (v, _, _) in mode_leaves})
                p_fn = f"{src}_{direction}_plane"
                lean_parts.append(
                    emit_cone_fn(p_fn, m_arg_decl, plane_w, nl, plane_vid, p_order, m_subs)
                )
                # Multi-outstanding initiators hold the accepted plane in a state register while
                # a request stalls: `select(held_state, latched_plane, comb_plane)`. Fresh
                # requests (`held_state = 0`) evaluate `comb_plane` for all mode inputs and prove
                # the latched plane is 0 for every unconditional/striped region; held requests
                # carry that latched 0 plane (`held_state = 0 ∨ latched_plane = 0`).
                _, p_root_op, p_root_args = nl.values[plane_vid]
                if p_root_op == "select":
                    sel_v, hi_v = int(p_root_args[0]), int(p_root_args[1])
                    mode_leaf_map = {v: (w, op) for (v, w, op) in mode_leaves}
                    if (sel_v in mode_leaf_map and hi_v in mode_leaf_map
                            and mode_leaf_map[sel_v] == (1, "state")
                            and mode_leaf_map[hi_v] == (plane_w, "state")):
                        latch_hyp = (
                            f"    (hlatch : mode{sel_v} = (0#1 : BitVec 1) ∨ "
                            f"mode{hi_v} = (0#{plane_w} : BitVec {plane_w}))\n"
                        )
                        latch_pass = " hlatch"

            taddr_expr = f"({p_fn} {m_call} ++ addr)" if p_fn else "addr"
            plane_zero_clause = (
                f"{p_fn} {m_call} = (0#{plane_w} : BitVec {plane_w}) ∧\n      "
                if p_fn else ""
            )
            unfold_list = f"{m_fn} {t_fn}" + (f" {p_fn}" if p_fn else "")

            for r in stripes:
                # Only sources that reach all members of this region decode it.
                if not all((mem["target"], mem["flow"]) in reached for mem in r["members"]):
                    continue
                rname = r["name"]
                base = r["base"]
                end = r["end"]
                g_bytes = r["stripe_bytes"]
                members = r["members"]
                n_mem = len(members)
                g = g_bytes.bit_length() - 1
                k = n_mem.bit_length() - 1
                dests = [flow_group[(mem["target"], mem["flow"])] for mem in members]

                df_name = f"expected_dest_{src}_{direction}_{rname}"
                lean_parts.append(emit_expected_dest_fn(df_name, k, dest_w, dests))

                bv_thm = f"decode_bv_{src}_{direction}_{rname}"
                hi_hyp_bv = (
                    f"    (hhi : addr < ({end}#{addr_w} : BitVec {addr_w}))\n"
                    if end < (1 << addr_w) else ""
                )
                lean_parts.append(f"""theorem {bv_thm} {m_arg_decl}
{latch_hyp}    (hlo : ({base}#{addr_w} : BitVec {addr_w}) ≤ addr)
{hi_hyp_bv}    : {plane_zero_clause}{m_fn} {m_call} = (1#1 : BitVec 1) ∧
      {t_fn} {taddr_expr} = {df_name} ((addr - ({base}#{addr_w} : BitVec {addr_w})).extractLsb' {g} {k}) := by
  unfold {unfold_list} {df_name}
  bv_decide""")

                spec_thm = f"decode_spec_{src}_{direction}_{rname}"
                hi_call = (
                    "(by rw [BitVec.lt_def]; simp only [BitVec.toNat_ofNat]; omega)"
                    if end < (1 << addr_w) else ""
                )
                hbv_expr = (
                    f"({bv_thm} {m_call}{latch_pass} hle {hi_call}).2"
                    if p_fn else f"{bv_thm} {m_call} hle {hi_call}"
                )
                lean_parts.append(f"""theorem {spec_thm} {m_arg_decl}
{latch_hyp}    (hlo : {base} ≤ addr.toNat) (hhi : addr.toNat < {end}) :
    {m_fn} {m_call} = (1#1 : BitVec 1) ∧
    {t_fn} {taddr_expr} = {df_name} (BitVec.ofNat {k} (Stripe.member {n_mem} {g_bytes} (addr.toNat - {base}))) := by
  have hle : ({base}#{addr_w} : BitVec {addr_w}) ≤ addr := by
    rw [BitVec.le_def]; simp only [BitVec.toNat_ofNat]; omega
  have hbv := {hbv_expr}
  have hsub : (addr - ({base}#{addr_w} : BitVec {addr_w})).toNat = addr.toNat - {base} := by
    simp [BitVec.toNat_sub_of_le hle]
  have hmem : (addr - ({base}#{addr_w} : BitVec {addr_w})).extractLsb' {g} {k} =
      BitVec.ofNat {k} (Stripe.member {n_mem} {g_bytes} (addr.toNat - {base})) := by
    apply BitVec.eq_of_toNat_eq
    have hlt := Stripe.member_lt (N := {n_mem}) {g_bytes} (addr.toNat - {base}) (by decide)
    rw [Stripe.member_bitvec, hsub, BitVec.toNat_ofNat, Nat.mod_eq_of_lt hlt]
  simpa [hmem] using hbv""")
                proved_theorems.extend([bv_thm, spec_thm])

            # Unconditional ordinary mappings still hit their own destination for every mode state.
            for idx, ow in enumerate(ordinary_windows):
                if ow["when"]:
                    continue
                key = (ow["target"], ow["flow"])
                if key not in reached:
                    continue
                ow_dest = flow_group[key]
                ow_b, ow_e = ow["base"], ow["end"]
                ow_thm = f"decode_ordinary_{src}_{direction}_{ow['target']}_{idx}"
                hi_hyp_ow = (
                    f"    (hhi : addr < ({ow_e}#{addr_w} : BitVec {addr_w}))\n"
                    if ow_e < (1 << addr_w) else ""
                )
                lean_parts.append(f"""theorem {ow_thm} {m_arg_decl}
{latch_hyp}    (hlo : ({ow_b}#{addr_w} : BitVec {addr_w}) ≤ addr)
{hi_hyp_ow}    : {plane_zero_clause}{m_fn} {m_call} = (1#1 : BitVec 1) ∧
      {t_fn} {taddr_expr} = ({ow_dest}#{dest_w} : BitVec {dest_w}) := by
  unfold {unfold_list}
  bv_decide""")
                proved_theorems.append(ow_thm)

            # Unmapped addresses (outside every region and ordinary window) miss for all mode states.
            miss_hyps = []
            for idx, r in enumerate(stripes):
                b, e = r["base"], r["end"]
                clauses = []
                if b > 0:
                    clauses.append(f"addr < ({b}#{addr_w} : BitVec {addr_w})")
                if e < (1 << addr_w):
                    clauses.append(f"({e}#{addr_w} : BitVec {addr_w}) ≤ addr")
                if clauses:
                    miss_hyps.append(f"    (hmr{idx} : {' ∨ '.join(clauses)})")
            for idx, ow in enumerate(ordinary_windows):
                ob, oe = ow["base"], ow["end"]
                clauses = []
                if ob > 0:
                    clauses.append(f"addr < ({ob}#{addr_w} : BitVec {addr_w})")
                if oe < (1 << addr_w):
                    clauses.append(f"({oe}#{addr_w} : BitVec {addr_w}) ≤ addr")
                if clauses:
                    miss_hyps.append(f"    (hmo{idx} : {' ∨ '.join(clauses)})")
            if miss_hyps:
                miss_thm = f"decode_miss_{src}_{direction}"
                lean_parts.append(f"""theorem {miss_thm} {m_arg_decl}
{chr(10).join(miss_hyps)}
    : {m_fn} {m_call} = (0#1 : BitVec 1) := by
  unfold {m_fn}
  bv_decide""")
                proved_theorems.append(miss_thm)

    # Step 3: Member outlet local-address and bijection proofs (awaddr and araddr).
    for r in stripes:
        rname = r["name"]
        base = r["base"]
        end = r["end"]
        size = r["size"]
        g_bytes = r["stripe_bytes"]
        members = r["members"]
        n_mem = len(members)
        g = g_bytes.bit_length() - 1
        k = n_mem.bit_length() - 1
        hi_bits = addr_w - (g + k)

        for mem in members:
            tgt = mem["target"]
            h_idx = mem["index"]
            local_base = mem["local"]
            for ch in ("awaddr", "araddr"):
                pname = f"nl_t_{tgt}_{ch}"
                if pname not in nl.drivers:
                    continue
                root_vid, port_w, order, state_leaves, restored_nodes = extract_outlet_cone(
                    nl, pname, transport_w
                )
                addr_state_vids = {lo_v: lo_w for (_, lo_v, lo_w) in restored_nodes}
                extra_states = [(v, w) for (v, w, _) in state_leaves if v not in addr_state_vids]

                arg_list = [f"(addr : BitVec {addr_w})"] + [
                    f"(st{v} : BitVec {w})" for (v, w) in extra_states
                ]
                arg_str = " ".join(arg_list)
                subs = {}
                for lo_v, lo_w in addr_state_vids.items():
                    if lo_w < addr_w:
                        subs[lo_v] = f"addr.extractLsb' 0 {lo_w}"
                    elif lo_w == addr_w:
                        subs[lo_v] = "addr"
                    else:
                        subs[lo_v] = f"BitVec.zeroExtend {lo_w} addr"
                for v, _ in extra_states:
                    subs[v] = f"st{v}"

                fn_local = f"outlet_{tgt}_{ch}_{rname}"
                lean_parts.append(
                    emit_cone_fn(fn_local, arg_str, port_w, nl, root_vid, order, subs)
                )

                rest_fns = []
                for idx, (rv, _, _) in enumerate(restored_nodes):
                    rfn = f"restored_{tgt}_{ch}_{rname}_{idx}"
                    r_order = [v for v in order if v <= rv]
                    lean_parts.append(
                        emit_cone_fn(rfn, arg_str, transport_w, nl, rv, r_order, subs)
                    )
                    rest_fns.append(rfn)

                extra_args = " ".join(f"st{v}" for (v, _) in extra_states)
                call_args = f"addr {extra_args}".strip()
                want_rest = (
                    f"BitVec.zeroExtend {transport_w} addr" if transport_w > addr_w else "addr"
                )
                rest_conj = " ∧ ".join(f"{rfn} {call_args} = {want_rest}" for rfn in rest_fns)
                hi_hyp_bv = (
                    f"    (hhi : addr < ({end}#{addr_w} : BitVec {addr_w}))\n"
                    if end < (1 << addr_w) else ""
                )
                bv_thm = f"outlet_bv_{tgt}_{ch}_{rname}"
                lean_parts.append(f"""theorem {bv_thm} {arg_str}
    (hlo : ({base}#{addr_w} : BitVec {addr_w}) ≤ addr)
{hi_hyp_bv}    : ({rest_conj}) ∧
      BitVec.zeroExtend {addr_w} ({fn_local} {call_args}) =
        ({local_base}#{addr_w} : BitVec {addr_w}) +
          ((0#{k} : BitVec {k}) ++
            (addr - ({base}#{addr_w} : BitVec {addr_w})).extractLsb' {g + k} {hi_bits} ++
            (addr - ({base}#{addr_w} : BitVec {addr_w})).extractLsb' 0 {g}) := by
  unfold {fn_local} {' '.join(rest_fns)}
  bv_decide""")

                bio_thm = f"outlet_bijection_{tgt}_{ch}_{rname}"
                hi_call = (
                    "(by rw [BitVec.lt_def]; simp only [BitVec.toNat_ofNat]; omega)"
                    if end < (1 << addr_w) else ""
                )
                lean_parts.append(f"""theorem {bio_thm} {arg_str}
    (hlo : {base} ≤ addr.toNat) (hhi : addr.toNat < {end}) :
    ({fn_local} {call_args}).toNat = {local_base} + Stripe.offset {n_mem} {g_bytes} (addr.toNat - {base}) ∧
    {base} + Stripe.inverse {n_mem} {g_bytes} (Stripe.member {n_mem} {g_bytes} (addr.toNat - {base}))
      (({fn_local} {call_args}).toNat - {local_base}) = addr.toNat := by
  have hle : ({base}#{addr_w} : BitVec {addr_w}) ≤ addr := by
    rw [BitVec.le_def]; simp only [BitVec.toNat_ofNat]; omega
  have hbv := ({bv_thm} {call_args} hle {hi_call}).2
  have hsub : (addr - ({base}#{addr_w} : BitVec {addr_w})).toNat = addr.toNat - {base} := by
    simp [BitVec.toNat_sub_of_le hle]
  have hoff_lt : Stripe.offset {n_mem} {g_bytes} (addr.toNat - {base}) < {size // n_mem} :=
    Stripe.offset_lt (N := {n_mem}) (G := {g_bytes}) (size := {size})
      (by decide) (by decide) (by decide) (by omega)
  have hcat_nat :
      ((0#{k} : BitVec {k}) ++
        (addr - ({base}#{addr_w} : BitVec {addr_w})).extractLsb' {g + k} {hi_bits} ++
        (addr - ({base}#{addr_w} : BitVec {addr_w})).extractLsb' 0 {g}).toNat =
      Stripe.offset {n_mem} {g_bytes} (addr.toNat - {base}) := by
    have h1 := Stripe.offset_bitvec (w := {addr_w}) (k := {k}) (g := {g})
      (addr - ({base}#{addr_w} : BitVec {addr_w})) (by decide)
    rw [hsub] at h1
    rw [BitVec.toNat_append, BitVec.toNat_append, BitVec.toNat_ofNat]
    simp only [Nat.zero_mod, Nat.zero_shiftLeft, Nat.zero_or, ← BitVec.toNat_append]
    exact h1
  have hlocal : ({fn_local} {call_args}).toNat = {local_base} + Stripe.offset {n_mem} {g_bytes} (addr.toNat - {base}) := by
    have htn := congrArg BitVec.toNat hbv
    rw [BitVec.toNat_setWidth, Nat.mod_eq_of_lt (Nat.lt_of_lt_of_le ({fn_local} {call_args}).isLt (by decide)),
        BitVec.toNat_add, BitVec.toNat_ofNat, hcat_nat,
        Nat.mod_eq_of_lt (by omega), Nat.mod_eq_of_lt (by omega)] at htn
    exact htn
  refine ⟨hlocal, ?_⟩
  rw [hlocal, Nat.add_sub_cancel_left, Stripe.inverse_left _ (by decide)]
  omega""")
                proved_theorems.extend([bv_thm, bio_thm])

            ri_thm = f"member_right_inverse_{tgt}_{rname}"
            lean_parts.append(f"""theorem {ri_thm} (m : Nat) (hm : m < {size // n_mem}) :
    Stripe.inverse {n_mem} {g_bytes} {h_idx} m < {size} ∧
    Stripe.member {n_mem} {g_bytes} (Stripe.inverse {n_mem} {g_bytes} {h_idx} m) = {h_idx} ∧
    Stripe.offset {n_mem} {g_bytes} (Stripe.inverse {n_mem} {g_bytes} {h_idx} m) = m :=
  ⟨Stripe.inverse_lt (N := {n_mem}) (G := {g_bytes}) (size := {size}) (by decide) (by decide) (by decide) hm,
   Stripe.inverse_right (N := {n_mem}) (G := {g_bytes}) (by decide) (by decide)⟩""")
            proved_theorems.append(ri_thm)

    lean_parts.append(f"end StripeProof_{name}")
    for thm in proved_theorems:
        lean_parts.append(f"#print axioms StripeProof_{name}.{thm}")

    proof_file = case_dir / f"Proof_{name}.lean"
    proof_file.write_text("\n\n".join(lean_parts) + "\n", encoding="utf-8")

    t0 = time.monotonic()
    res = run_cmd(["lake", "env", "lean", str(proof_file)], cwd=lean_root)
    dt = time.monotonic() - t0
    if res.returncode != 0:
        raise AssertionError(
            f"Lean proof failed for {name} ({dt:.1f}s):\n{res.stdout}\nProof file: {proof_file}"
        )
    if "sorry" in res.stdout:
        raise AssertionError(f"Lean proof for {name} contains sorry:\n{res.stdout}")

    for match in re.finditer(r"'([^']+)' depends on axioms: \[([^\]]*)\]", res.stdout):
        tname = match.group(1)
        ax = {a.strip() for a in match.group(2).split(",") if a.strip()}
        limit = ALLOWED_AXIOMS if ".member_right_inverse_" in tname else BV_ALLOWED_AXIOMS
        extra = ax - limit
        if extra:
            raise AssertionError(f"{tname} uses unexpected axioms {sorted(extra)}")

    print(f"PASS {name}: NetlistCheck + {len(proved_theorems)} Lean RTL theorems ({dt:.1f}s)")
    assert not case_dir.is_symlink()
    assert case_dir.resolve() != work.resolve() and case_dir.resolve().is_relative_to(work.resolve())
    shutil.rmtree(case_dir)
    return proved_theorems


def default_designs():
    # 1. 32-bit, 2 AXI4 initiators (128-bit & 32-bit), 4 x 64-bit members, G = 64, non-zero locals
    d32 = """schema_version: 10
name: stripe32
address_width: 32
clock_domains:
  - {name: main, clock_port: aclk, reset_port: aresetn, gated: false}
reset_ports: [{name: aresetn}]
initiators:
  - {name: cpu0, clock_domain: main, protocol: axi4, data_width: 128, address_width: 32, id_width: 4, len_width: 8, max_outstanding: 4}
  - {name: cpu1, clock_domain: main, protocol: axi4, data_width: 32, address_width: 32, id_width: 4, len_width: 8, max_outstanding: 2}
targets:
  - {name: ddr0, clock_domain: main, protocol: axi4, data_width: 64, address_width: 16, id_width: 8, len_width: 8, attributes: amba}
  - {name: ddr1, clock_domain: main, protocol: axi4, data_width: 64, address_width: 16, id_width: 8, len_width: 8, attributes: amba}
  - {name: ddr2, clock_domain: main, protocol: axi4, data_width: 64, address_width: 16, id_width: 8, len_width: 8, attributes: amba}
  - {name: ddr3, clock_domain: main, protocol: axi4, data_width: 64, address_width: 16, id_width: 8, len_width: 8, attributes: amba}
address_stripes:
  - name: dram
    base: '0x80000000'
    size: '0x4000'
    stripe_bytes: 64
    members:
      - {target: ddr0, local_address: '0x0'}
      - {target: ddr1, local_address: '0x1000'}
      - {target: ddr2, local_address: '0x2000'}
      - {target: ddr3, local_address: '0x3000'}
connectivity: all
output: {backend: verilog, language: verilog_2001}
"""

    # 2. Full 48-bit address space, 4 members, G = 256, non-zero 48-bit region base & local bases
    d48 = """schema_version: 10
name: stripe48
address_width: 48
clock_domains:
  - {name: main, clock_port: aclk, reset_port: aresetn, gated: false}
reset_ports: [{name: aresetn}]
initiators:
  - {name: cpu0, clock_domain: main, protocol: axi4, data_width: 64, address_width: 48, id_width: 4, len_width: 8, max_outstanding: 2}
targets:
  - {name: ddr0, clock_domain: main, protocol: axi4, data_width: 64, address_width: 48, id_width: 6, len_width: 8, attributes: amba}
  - {name: ddr1, clock_domain: main, protocol: axi4, data_width: 64, address_width: 48, id_width: 6, len_width: 8, attributes: amba}
  - {name: ddr2, clock_domain: main, protocol: axi4, data_width: 64, address_width: 48, id_width: 6, len_width: 8, attributes: amba}
  - {name: ddr3, clock_domain: main, protocol: axi4, data_width: 64, address_width: 48, id_width: 6, len_width: 8, attributes: amba}
address_stripes:
  - name: dram
    base: '0x100000000000'
    size: '0x100000000'
    stripe_bytes: 256
    members:
      - {target: ddr0, local_address: '0x0'}
      - {target: ddr1, local_address: '0x10000000'}
      - {target: ddr2, local_address: '0x20000000'}
      - {target: ddr3, local_address: '0x30000000'}
connectivity: all
output: {backend: verilog, language: verilog_2001}
"""

    # 3. Full 48-bit address space, 8 members, G = 4096, mixed with ordinary SRAM mapping
    tgts_8 = "  - {name: sram, clock_domain: main, protocol: axi4, data_width: 64, address_width: 32, id_width: 6, len_width: 8, attributes: amba, mappings: [{base: '0x0', size: '0x10000'}]}\n"
    tgts_8 += "\n".join(
        f"  - {{name: ddr{h}, clock_domain: main, protocol: axi4, data_width: 64, address_width: 48, id_width: 6, len_width: 8, attributes: amba}}"
        for h in range(8)
    )
    mems_8 = "\n".join(
        f"      - {{target: ddr{h}, local_address: '0x{h * 0x20000000:x}'}}" for h in range(8)
    )
    d48_mix = f"""schema_version: 10
name: stripe48_mix
address_width: 48
clock_domains:
  - {{name: main, clock_port: aclk, reset_port: aresetn, gated: false}}
reset_ports: [{{name: aresetn}}]
initiators:
  - {{name: cpu0, clock_domain: main, protocol: axi4, data_width: 64, address_width: 48, id_width: 4, len_width: 8, max_outstanding: 2}}
targets:
{tgts_8}
address_stripes:
  - name: dram
    base: '0x200000000000'
    size: '0x80000000'
    stripe_bytes: 4096
    members:
{mems_8}
connectivity: all
output: {{backend: verilog, language: verilog_2001}}
"""

    # 4. Striped region combined with address_selectors (boot remap mode inputs)
    d_mode = """schema_version: 10
name: stripe_mode
address_width: 32
clock_domains:
  - {name: main, clock_port: aclk, reset_port: aresetn, gated: false}
reset_ports: [{name: aresetn}]
address_inputs:
  - {name: boot, width: 1, clock_domain: main}
address_selectors:
  - {name: rom, equals: {boot: 1}}
initiators:
  - {name: cpu, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8, max_outstanding: 4}
  - {name: one, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8}
targets:
  - {name: ddr0, clock_domain: main, protocol: axi4, data_width: 32, address_width: 16, id_width: 8, len_width: 8, attributes: amba}
  - {name: ddr1, clock_domain: main, protocol: axi4, data_width: 32, address_width: 16, id_width: 8, len_width: 8, attributes: amba}
  - {name: ddr2, clock_domain: main, protocol: axi4, data_width: 32, address_width: 16, id_width: 8, len_width: 8, attributes: amba}
  - {name: ddr3, clock_domain: main, protocol: axi4, data_width: 32, address_width: 16, id_width: 8, len_width: 8, attributes: amba}
  - {name: ram, clock_domain: main, protocol: axi4, data_width: 32, address_width: 16, id_width: 8, len_width: 8, attributes: amba, mappings: [{base: '0x0', size: '0x2000', when: {rom: false}}, {base: '0x10000', size: '0x2000'}]}
  - {name: rom, clock_domain: main, protocol: axi4, data_width: 32, address_width: 16, id_width: 8, len_width: 8, attributes: amba, mappings: [{base: '0x0', size: '0x1000', when: {rom: true}}]}
address_stripes:
  - name: dram
    base: '0x80000000'
    size: '0x4000'
    stripe_bytes: 64
    members:
      - {target: ddr0}
      - {target: ddr1}
      - {target: ddr2}
      - {target: ddr3}
connectivity: all
output: {backend: verilog, language: verilog_2001}
"""
    return [
        ("stripe32", d32),
        ("stripe48", d48),
        ("stripe48_mix", d48_mix),
        ("stripe_mode", d_mode),
    ]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", required=True)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--lean-root", type=Path, default=Path(__file__).resolve().parent.parent)
    parser.add_argument("--sat-solver", default=os.environ.get("NOCLOOM_SAT_SOLVER"))
    parser.add_argument("--yaml", type=Path, action="append", default=[])
    args = parser.parse_args()

    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    lean_root, netlist_check = build_lean_env(args.lean_root.resolve(), work)

    designs = default_designs()
    for ypath in args.yaml:
        designs.append((ypath.stem, ypath.read_text(encoding="utf-8")))

    total = 0
    for name, text in designs:
        thms = prove_design(args.cli, netlist_check, lean_root, work, name, text, args.sat_solver)
        total += len(thms)
    print(f"STRIPE_RTL_LEAN_PASS designs={len(designs)} theorems={total}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
