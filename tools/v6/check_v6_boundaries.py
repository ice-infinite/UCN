#!/usr/bin/env python3
"""Fail-closed source boundary checks for the active UCN v6 implementation."""

from __future__ import annotations

import argparse
import re
from pathlib import Path


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, required=True)
    args = parser.parse_args()
    root = args.root.resolve()
    errors: list[str] = []
    runtime_files = sorted((root / "src" / "core").rglob("*.c"))
    for directory in (
        "wire", "adapter", "runtime", "persistence", "security",
        "admission", "capability", "routing", "transport", "service", "realtime",
        "group", "cluster", "native",
    ):
        runtime_files.extend(sorted((root / "src" / directory).rglob("*.c")))
    public_files = sorted((root / "include" / "ucn").rglob("*.h"))
    if not runtime_files or not public_files:
        errors.append("v6 source/header set is empty")

    heap_pattern = re.compile(r"\b(malloc|calloc|realloc|free|alloca)\s*\(")
    old_include = re.compile(
        r"#\s*include\s*[<\"]ucn/(?!ucn\.h[>\"]|"
        r"ucn_(?:simplified|types|config|driver|product|core|persistence|native|native_backend)\.h[>\"])")
    for path in runtime_files + public_files:
        text = path.read_text(encoding="utf-8")
        relative = path.relative_to(root).as_posix()
        if heap_pattern.search(text):
            errors.append(f"runtime heap API in {relative}")
        if old_include.search(text):
            errors.append(f"legacy public include in {relative}")
        if "TODO" in text or "FIXME" in text:
            errors.append(f"unfinished marker in {relative}")

    active_surface = "\n".join(
        path.read_text(encoding="utf-8")
        for path in runtime_files + public_files
    )
    old_api = re.search(r"\b(?:ucn_v6_|UCN_V6_)\w+", active_surface)
    if old_api:
        errors.append(f"pre-simplification v6 API remains: {old_api.group()}")

    cluster_text = "\n".join(
        path.read_text(encoding="utf-8")
        for path in runtime_files + public_files
        if "cluster" in path.name
    )
    realtime_text = "\n".join(
        path.read_text(encoding="utf-8")
        for path in runtime_files + public_files
        if "realtime" in path.name
    )
    if re.search(r"ucn_i_realtime", cluster_text):
        errors.append("Cluster depends on Realtime")
    if re.search(r"ucn_i_cluster", realtime_text):
        errors.append("Realtime depends on Cluster")

    cmake = (root / "CMakeLists.txt").read_text(encoding="utf-8")
    required_targets = (
        "ucn_common", "ucn_coordinator", "ucn_wire", "ucn_adapter",
        "ucn_kernel", "ucn_simplified", "ucn_persistence", "ucn_native",
    )
    for target in required_targets:
        if f"add_library({target} " not in cmake:
            errors.append(f"missing CMake target {target}")
    if not re.search(r"project\s*\(\s*UCN\s+VERSION\s+6\.0\.0\b", cmake):
        errors.append("CMake project is not the v6-only release surface")
    forbidden_cmake = (
        "UCN_BUILD_V6_EXPERIMENTAL",
        "UCN_CLUSTER_ENABLE_V3_COMPAT",
        "UCN_ENABLE_WIRE_V4_RELEASE_GATES",
        "UCN_BUILD_CLUSTER_TAKEOVER_EXPERIMENTAL",
        "UCN_BUILD_CLUSTER_HANDOVER_EXPERIMENTAL",
        "UCN_BUILD_CLUSTER_REKEY_EXPERIMENTAL",
    )
    for token in forbidden_cmake:
        if token in cmake:
            errors.append(f"legacy CMake option remains: {token}")

    legacy_paths: list[Path] = []
    allowed_source_roots = (
        root / "src" / "core",
        root / "src" / "internal", root / "src" / "wire",
        root / "src" / "adapter", root / "src" / "runtime",
        root / "src" / "persistence", root / "src" / "security",
        root / "src" / "admission", root / "src" / "capability",
        root / "src" / "routing",
        root / "src" / "transport", root / "src" / "service",
        root / "src" / "realtime", root / "src" / "group",
        root / "src" / "cluster",
        root / "src" / "native",
    )
    for path in (root / "src").rglob("*"):
        if path.is_file() and not any(base in path.parents for base in allowed_source_roots):
            legacy_paths.append(path)
    for path in (root / "include" / "ucn").rglob("*"):
        if (path.is_file() and (path.parent != root / "include" / "ucn" or path.name not in (
                "ucn.h", "ucn_simplified.h", "ucn_types.h",
                "ucn_config.h", "ucn_driver.h",
                "ucn_product.h", "ucn_core.h", "ucn_persistence.h", "ucn_native.h", "ucn_native_backend.h", "ucn.hpp"))):
            legacy_paths.append(path)
    for path in (root / "tests").rglob("*"):
        if (path.is_file() and
                (root / "tests" / "simplified") not in path.parents):
            legacy_paths.append(path)
    for path in (root / "tools").rglob("*"):
        if (path.is_file() and "__pycache__" not in path.parts and
                (root / "tools" / "v6") not in path.parents):
            legacy_paths.append(path)
    for path in sorted(legacy_paths):
        errors.append(f"legacy release asset remains: {path.relative_to(root)}")

    umbrella = (root / "include" / "ucn" / "ucn.h")
    if not umbrella.is_file():
        errors.append("v6 public umbrella header is missing")
    elif '#include "ucn/ucn_simplified.h"' not in umbrella.read_text(encoding="utf-8"):
        errors.append("public umbrella does not select the simplified API")

    if errors:
        for error in errors:
            print(f"V6_BOUNDARY_ERROR: {error}")
        return 1
    print(
        "V6_BOUNDARY_OK "
        f"runtime_files={len(runtime_files)} public_headers={len(public_files)}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
