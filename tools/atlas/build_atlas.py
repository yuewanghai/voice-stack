#!/usr/bin/env python3
"""Build docs/atlas/atlas.json and docs/atlas/index.html from atlas.yaml.

The Atlas is a single-page, dependency-free HTML view. This script owns the
layout pass, schema checks and JSON embedding so the page never hand-maintains
coordinates or a second copy of the graph.
"""
from __future__ import annotations

import json
import os
import re
import subprocess
import sys
from pathlib import Path
from typing import Any

try:
    import yaml
except ImportError:  # pragma: no cover
    print("需要 PyYAML：python3 -m pip install --user pyyaml", file=sys.stderr)
    raise

ROOT = Path(__file__).resolve().parents[2]
DATA = ROOT / "docs" / "atlas" / "atlas.yaml"
OUT_JSON = ROOT / "docs" / "atlas" / "atlas.json"
OUT_HTML = ROOT / "docs" / "atlas" / "index.html"
TEMPLATE = ROOT / "tools" / "atlas" / "template.html"

LEVELS = {"L0", "L1", "L2"}
NODE_KINDS = {
    "module", "component", "thread", "queue", "state", "port",
    "external_service", "test", "adr", "source_symbol",
}
EDGE_KINDS = {
    "control", "audio", "snapshot", "lifecycle", "error", "evidence",
    "transitions", "data",
}
FILTERS = {"control", "audio", "snapshot", "lifecycle", "error", "evidence"}
STATUSES = {"design", "implemented", "verified", "deprecated", "archived", "gap", "external"}
SYNCS = {"sync", "async", "none"}

LAYOUT_GAP = {
    "L0": (220, 150),
    "L1": (210, 150),
    "L2": (210, 130),
}


def fail(msg: str) -> None:
    print(f"ATLAS ERROR: {msg}", file=sys.stderr)
    raise SystemExit(1)


def load_yaml() -> dict[str, Any]:
    try:
        data = yaml.safe_load(DATA.read_text(encoding="utf-8"))
    except Exception as exc:
        fail(f"atlas.yaml 解析失败：{exc}")
    if not isinstance(data, dict):
        fail("atlas.yaml 根节点必须是 mapping")
    return data


def check_commit(commit: str) -> None:
    try:
        subprocess.run(
            ["git", "rev-parse", "--verify", commit],
            cwd=ROOT,
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
    except Exception:
        fail(f"verified_commit 无法解析：{commit}")


def check_source(src: Any, where: str) -> None:
    if not src:
        return
    if isinstance(src, str):
        path = src
        symbol = None
    elif isinstance(src, dict):
        path = src.get("path")
        symbol = src.get("symbol")
    else:
        fail(f"{where}: source 必须是字符串或 {{path,symbol}}")
    if not path:
        fail(f"{where}: source 缺少 path")
    full = ROOT / path
    if not full.exists():
        fail(f"{where}: source 路径不存在：{path}")
    if symbol and full.is_file():
        text = full.read_text(encoding="utf-8", errors="ignore")
        if symbol not in text:
            fail(f"{where}: source 符号不存在：{path} :: {symbol}")


def validate(data: dict[str, Any]) -> None:
    if data.get("schema_version") != 1:
        fail("schema_version 必须是 1")
    commit = data.get("verified_commit")
    if commit:
        check_commit(commit)

    nodes = data.get("nodes") or []
    edges = data.get("edges") or []
    if not nodes or not edges:
        fail("nodes / edges 不能为空")

    ids: set[str] = set()
    for n in nodes:
        nid = n.get("id")
        if not nid:
            fail("node 缺少 id")
        if nid in ids:
            fail(f"重复 node id：{nid}")
        ids.add(nid)
        if n.get("level") not in LEVELS:
            fail(f"{nid}: level 非法")
        if n.get("kind") not in NODE_KINDS:
            fail(f"{nid}: kind 非法：{n.get('kind')}")
        if n.get("status") not in STATUSES:
            fail(f"{nid}: status 非法：{n.get('status')}")
        layout = n.get("layout")
        if not isinstance(layout, dict) or not all(k in layout for k in ("col", "row", "w", "h")):
            fail(f"{nid}: layout 缺 col/row/w/h")
        if n.get("level") != "L0" and not n.get("parent"):
            fail(f"{nid}: 非 L0 节点必须有 parent")
        if n.get("parent") and n["parent"] not in ids and n.get("level") == "L2":
            # L2 parent 是 L1 节点；先允许，后面统一检查
            pass
        check_source(n.get("source"), f"node {nid}")

    for n in nodes:
        parent = n.get("parent")
        if parent and parent not in ids:
            fail(f"{n.get('id')}: parent 不存在：{parent}")

    edge_ids: set[str] = set()
    for e in edges:
        eid = e.get("id")
        if not eid:
            fail("edge 缺少 id")
        if eid in edge_ids:
            fail(f"重复 edge id：{eid}")
        edge_ids.add(eid)
        if e.get("level") not in LEVELS:
            fail(f"{eid}: level 非法")
        if e.get("kind") not in EDGE_KINDS:
            fail(f"{eid}: kind 非法：{e.get('kind')}")
        if e.get("from") not in ids:
            fail(f"{eid}: from 不存在：{e.get('from')}")
        if e.get("to") not in ids:
            fail(f"{eid}: to 不存在：{e.get('to')}")
        if e.get("sync") not in SYNCS:
            fail(f"{eid}: sync 非法")
        if e.get("direction") not in {"forward", "self", "back"}:
            fail(f"{eid}: direction 非法")
        for key in ("caller", "callee", "payload", "returns", "failure"):
            if e.get(key) is None or e.get(key) == "":
                fail(f"{eid}: 缺少 {key}")
        if e.get("status") not in STATUSES:
            fail(f"{eid}: status 非法")
        filt = e.get("filter", e.get("kind"))
        if filt not in FILTERS:
            fail(f"{eid}: filter 非法：{filt}")
        check_source(e.get("source"), f"edge {eid}")
        if e.get("kind") == "transitions":
            for key in ("event", "guard", "action", "snapshot"):
                if not e.get(key):
                    fail(f"{eid}: transition 缺少 {key}")
            if not e.get("tests"):
                fail(f"{eid}: transition 必须有 tests")

    # 每个 L0 模块至少接一条边，避免“孤立模块卡”。
    degree: dict[str, int] = {n["id"]: 0 for n in nodes if n.get("level") == "L0"}
    for e in edges:
        for k in ("from", "to"):
            if e[k] in degree:
                degree[e[k]] += 1
    for nid, deg in degree.items():
        if deg == 0:
            fail(f"{nid}: L0 模块没有边，不能作为孤立节点")

    # 公共符号必须出现在头文件里。
    for m in data.get("modules") or []:
        header = m.get("header")
        symbols = m.get("symbols") or []
        if not header:
            continue
        path = ROOT / header
        if not path.exists():
            fail(f"module {m.get('id')}: header 不存在：{header}")
        text = path.read_text(encoding="utf-8", errors="ignore")
        for sym in symbols:
            if sym not in text:
                fail(f"module {m.get('id')}: 公共符号不存在：{sym}")


def layout_nodes(nodes: list[dict[str, Any]]) -> None:
    for n in nodes:
        level = n["level"]
        gap_x, gap_y = LAYOUT_GAP[level]
        l = n["layout"]
        n["x"] = 40 + int(l["col"]) * gap_x
        n["y"] = 40 + int(l["row"]) * gap_y
        n["w"] = int(l["w"])
        n["h"] = int(l["h"])
        n["cx"] = n["x"] + n["w"] / 2
        n["cy"] = n["y"] + n["h"] / 2


def module_rollup(nodes: list[dict[str, Any]], module_id: str) -> str | None:
    children = [
        n for n in nodes
        if n.get("level") == "L1" and n.get("module") == module_id
    ]
    if not children:
        return None
    statuses = {n.get("status") for n in children}
    if "gap" in statuses:
        return "gap"
    if "design" in statuses:
        return "design"
    if statuses == {"verified"}:
        return "verified"
    if "implemented" in statuses:
        return "implemented"
    return None


def add_rollups(nodes: list[dict[str, Any]]) -> None:
    for n in nodes:
        if n.get("level") == "L0" and n.get("kind") == "module":
            r = module_rollup(nodes, n.get("module"))
            if r:
                n["rollup"] = r


def build_views(nodes: list[dict[str, Any]], edges: list[dict[str, Any]]) -> dict[str, Any]:
    views: dict[str, Any] = {}

    def add_view(key: str, level: str, module: str | None, label: str) -> None:
        ns = [
            n for n in nodes
            if n.get("level") == level and (module is None or n.get("module") == module)
        ]
        es = [
            e for e in edges
            if e.get("level") == level and (module is None or e.get("module") == module)
        ]
        if not ns:
            return
        minx = min(n["x"] for n in ns)
        miny = min(n["y"] for n in ns)
        maxx = max(n["x"] + n["w"] for n in ns)
        maxy = max(n["y"] + n["h"] for n in ns)
        views[key] = {
            "id": key,
            "level": level,
            "module": module,
            "label": label,
            "nodeIds": [n["id"] for n in ns],
            "edgeIds": [e["id"] for e in es],
            "bounds": {"x": minx - 30, "y": miny - 50, "w": maxx - minx + 60, "h": maxy - miny + 90},
            "counts": {"nodes": len(ns), "edges": len(es)},
        }

    add_view("L0", "L0", None, "System")
    for m in ("asr", "capture", "ui"):
        add_view(f"L1/{m}", "L1", m, m.upper())
    add_view("L2/asr", "L2", "asr", "ASR / TaskState")
    return views


def build_payload(data: dict[str, Any]) -> dict[str, Any]:
    nodes = data["nodes"]
    edges = data["edges"]
    layout_nodes(nodes)
    add_rollups(nodes)
    for e in edges:
        e.setdefault("filter", e["kind"])
        e.setdefault("label", e["kind"])

    meta = {
        "project": data.get("project"),
        "version": data.get("version"),
        "verified_commit": data.get("verified_commit"),
        "schema_version": data.get("schema_version"),
        "default_level": data.get("default_level", "L0"),
    }
    views = build_views(nodes, edges)
    return {
        "meta": meta,
        "levels": data.get("levels", []),
        "modules": data.get("modules", []),
        "nodes": nodes,
        "edges": edges,
        "views": views,
    }


def validate_views(payload: dict[str, Any]) -> None:
    node_ids = {n["id"] for n in payload["nodes"]}
    edge_ids = {e["id"] for e in payload["edges"]}
    memberships: dict[str, list[str]] = {nid: [] for nid in node_ids}
    for key, view in payload["views"].items():
        view_nodes = set(view["nodeIds"])
        view_edges = set(view["edgeIds"])
        if not view_nodes:
            fail(f"view {key}: 没有节点")
        for nid in view_nodes:
            if nid not in node_ids:
                fail(f"view {key}: 节点不存在：{nid}")
            memberships[nid].append(key)
        for eid in view_edges:
            if eid not in edge_ids:
                fail(f"view {key}: 边不存在：{eid}")
            e = next(x for x in payload["edges"] if x["id"] == eid)
            for endpoint in (e["from"], e["to"]):
                if endpoint not in view_nodes:
                    fail(f"view {key}: 边 {eid} 的端点 {endpoint} 不在同视图，绘制会丢失")
    orphaned = [nid for nid, keys in memberships.items() if not keys]
    if orphaned:
        fail("节点没有出现在任何视图：" + ", ".join(orphaned))


def write_html(payload: dict[str, Any]) -> None:
    template = TEMPLATE.read_text(encoding="utf-8")
    data_json = json.dumps(payload, ensure_ascii=False, separators=(",", ":")).replace("</", "<\\/")
    html = template.replace("__ATLAS_DATA__", data_json)
    OUT_HTML.write_text(html, encoding="utf-8")
    print(f"wrote {OUT_JSON.relative_to(ROOT)} ({len(json.dumps(payload)) / 1024:.1f} KB)")
    print(f"wrote {OUT_HTML.relative_to(ROOT)} ({len(html) / 1024:.1f} KB)")


def main() -> None:
    data = load_yaml()
    validate(data)
    payload = build_payload(data)
    validate_views(payload)
    OUT_JSON.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
    write_html(payload)
    print(f"nodes={len(payload['nodes'])} edges={len(payload['edges'])} views={len(payload['views'])}")


if __name__ == "__main__":
    main()
