#!/usr/bin/env python3
"""Rebuild and exercise the independent C↔Rust Native peers; Host evidence only."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

from run_rust_software_matrix import source_snapshot

ROOT = Path(__file__).resolve().parents[2]
CONFIGS = (('full-debug', 'FULL', 'Debug'), ('full-release', 'FULL', 'Release'),
           ('lite-minsizerel', 'LITE', 'MinSizeRel'))
EXPECTED = 18
EXPECTED_MESH = 12
ORIGIN_REAUTH_ORACLE = ROOT / 'tools/v6/check_origin_reauth_oracle.py'


def check_build(build: Path, source: Path, profile: str, config: str) -> None:
    cache = dict(re.findall(r'^([^#/:=][^:=\n]*):[^=\n]+=([^\n]*)$',
                           (build / 'CMakeCache.txt').read_text(encoding='utf-8'), re.M))
    required = {'UCN_PROFILE': profile, 'CMAKE_BUILD_TYPE': config, 'UCN_BUILD_TESTS': 'ON',
                **{f'UCN_FEATURE_{f}': 'ON' for f in ('NATIVE', 'NATIVE_DYNAMIC', 'PERSISTENCE')}}
    configured_source = cache.get('CMAKE_HOME_DIRECTORY')
    if not configured_source or Path(configured_source).resolve() != source.resolve() or not all(
        cache.get(key) == value for key, value in required.items()
    ):
        raise ValueError(f'{build}: expected this checkout, {profile} {config}, Native Dynamic and tests enabled')


def check_result(output: str, expected: int = EXPECTED) -> int:
    matched = re.findall(r'^test result: ok\. (\d+) passed; 0 failed; 0 ignored;', output, re.M)
    if matched != [str(expected)]:
        raise ValueError(f'expected all {expected} real interop tests, found {matched}')
    return int(matched[0])


def fingerprint() -> dict[str, str]:
    members = source_snapshot()
    uart = ROOT / 'hardware/c/esp32s3-native-uart'
    for path in [Path(__file__), ORIGIN_REAUTH_ORACLE, *(ROOT / 'tests/simplified').rglob('*.h'),
                 uart / 'ucn_product_uart.h', uart / 'ucn_product_uart.c',
                 uart / 'ucn_product_boot.h', uart / 'ucn_product_boot.c']:
        members[path.relative_to(ROOT).as_posix()] = hashlib.sha256(path.read_bytes()).hexdigest()
    return members


def record(command: list[str], cwd: Path, log: Path, env: dict[str, str] | None = None) -> str:
    run = subprocess.run(command, cwd=cwd, env=env, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, encoding='utf-8', errors='replace')
    log.write_text(run.stdout, encoding='utf-8')
    if run.returncode != 0:
        raise ValueError(f'{command[0]} exited {run.returncode}; see {log}')
    return run.stdout


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-root', type=Path, required=True, help='parent of three configured C build dirs')
    parser.add_argument('--output', type=Path, required=True, help='new directory outside the checkout')
    parser.add_argument('--cargo', default=shutil.which('cargo') or str(Path.home() / '.cargo/bin/cargo.exe'))
    args = parser.parse_args()
    destination = args.output.resolve()
    if destination == ROOT or ROOT in destination.parents:
        raise ValueError('evidence output must not mutate the checkout')
    builds = [(name, args.build_root.resolve() / name, profile, config) for name, profile, config in CONFIGS]
    for _, directory, profile, config in builds:
        check_build(directory, ROOT, profile, config)
    destination.mkdir(parents=True, exist_ok=False)
    before = fingerprint()
    base = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True).strip()
    record([sys.executable, '-B', str(ORIGIN_REAUTH_ORACLE)], ROOT, destination / 'origin-reauth-oracle.log')
    results = []
    for name, directory, _, _ in builds:
        record(['cmake', '--build', str(directory), '--target', 'ucn_native_capability_tests',
                'ucn_native_match_tests'],
               ROOT, destination / f'{name}-build.log')
        peer = directory / ('ucn_native_capability_tests.exe' if os.name == 'nt' else 'ucn_native_capability_tests')
        peer_digest = hashlib.sha256(peer.read_bytes()).hexdigest()
        output = record([args.cargo, 'test', '--offline', '--locked', '-p', 'ucn-runtime', '--features',
                         'native-routed', '--test', 'bootstrap_runtime', 'mixed_capability', '--', '--ignored'],
                        ROOT / 'rust', destination / f'{name}-interop.log',
                        {**os.environ, 'UCN_MIXED_C_PEER': str(peer)})
        if peer_digest != hashlib.sha256(peer.read_bytes()).hexdigest():
            raise ValueError(f'{peer}: binary changed during execution')
        count = check_result(output)
        mesh = directory / ('ucn_native_match_tests.exe' if os.name == 'nt' else 'ucn_native_match_tests')
        mesh_digest = hashlib.sha256(mesh.read_bytes()).hexdigest()
        mesh_output = record([args.cargo, 'test', '--offline', '--locked', '-p', 'ucn-runtime', '--features',
                              'native-routed', '--test', 'bootstrap_runtime', 'mixed_msg_m6_relay', '--', '--ignored'],
                             ROOT / 'rust', destination / f'{name}-mesh-interop.log',
                             {**os.environ, 'UCN_MIXED_C_MESH': str(mesh)})
        if mesh_digest != hashlib.sha256(mesh.read_bytes()).hexdigest():
            raise ValueError(f'{mesh}: binary changed during execution')
        mesh_count = check_result(mesh_output, EXPECTED_MESH)
        results.append({'configuration': name, 'tests': count, 'c_peer_sha256': peer_digest,
                        'mesh_tests': mesh_count, 'c_mesh_sha256': mesh_digest})
        print(f'{name}: direct {count}/{count}; relayed {mesh_count}/{mesh_count}', flush=True)
    if before != fingerprint() or base != subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True).strip():
        raise ValueError('source changed during execution; rerun against stable inputs')
    report = {'scope': 'host_software_only', 'carrier': 'slip_crc16_ccitt_false',
              'mesh_carrier': 'host_pipe_raw_driver_frames',
              'origin_reauth_oracle_passed': True,
              'release_ready': False, 'base_commit': base,
              'source_sha256': before, 'results': results}
    (destination / 'host-interop.json').write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f'NATIVE_INTEROP_GATE_ERROR {error}')
