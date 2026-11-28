#!/usr/bin/env python3
"""Acceptance check for the M0 BTDIAG diagnostic kernel produced by CI.

Verifies, on the host, that the linked native kernel:
  1. is a little-endian 64-bit Mach-O MH_EXECUTE for arm64 / arm64e;
  2. carries the BTDIAG boot markers emitted by m0-btdiag-emitter.patch;
  3. carries the HARDWARE_PROBE_DISABLED gate and every NO_* gate token;
  4. does NOT carry the USB/BT hardware probe markers used by the mainline;
  5. records a stable SHA-256 and UUID/LC_UUID when present.

This tool never touches a device, ESP, or the network. It only reads a file.
Exit 0 on full pass, 1 on any failure. JSON report goes to --output.
"""
import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

REQUIRED_MARKERS = [
    b"BTDIAG phase=BOOT mode=M0 probe=HARDWARE_PROBE_DISABLED",
    b"marker=m0-btdiag-emitter-v1",
    b"BTDIAG gate=NO_GPIO NO_REGULATOR NO_UART NO_HCI NO_FIRMWARE",
    b"NO_QUALCOMM_INIT",
]
FORBIDDEN_MARKERS = [
    b"BTDIAG mode=M1",
    b"qca_read_soc_version",
    b"qca_uart_setup",
    b"crbtfw32",
    b"crnv32",
]
MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_ARM64 = 0x0100000C
CPU_TYPE_ARM64E = 0x0200000C
MH_EXECUTE = 0x2


def parse_args():
    p = argparse.ArgumentParser()
    p.add_argument("--kernel", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--expect-sha256", default="", help="optional pinned SHA-256 to match")
    return p.parse_args()


def check(data: bytes, expect_sha: str):
    results = []

    def add(name, ok, detail):
        results.append({"check": name, "status": "PASS" if ok else "FAIL", "detail": detail})

    if len(data) < 32:
        add("mach_min_size", False, f"file too small: {len(data)}")
        return results, hashlib.sha256(data).hexdigest(), None

    magic, cputype, cpusub, filetype, ncmds = struct.unpack_from("<IIIII", data, 0)
    add("mach_magic_64", magic == MH_MAGIC_64, f"magic=0x{magic:08x}")
    add("arm64_family", cputype in (CPU_TYPE_ARM64, CPU_TYPE_ARM64E),
        f"cputype=0x{cputype:08x}")
    add("mh_execute", filetype == MH_EXECUTE, f"filetype=0x{filetype:x}")

    # Walk load commands, record LC_UUID if present.
    uuid = None
    off = 32
    for _ in range(ncmds):
        if off + 8 > len(data):
            break
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmd == 0x1B and cmdsize >= 24:  # LC_UUID
            uuid = data[off + 8:off + 24].hex()
        if cmdsize < 8:
            break
        off += cmdsize
    add("load_commands_walked", off <= len(data), f"parsed_end={off} size={len(data)}")
    add("lc_uuid_present", uuid is not None, f"uuid={uuid}")

    sha = hashlib.sha256(data).hexdigest()
    add("sha256_recorded", True, sha)
    if expect_sha:
        add("sha256_matches_expected", sha == expect_sha,
            f"expected={expect_sha} actual={sha}")

    for marker in REQUIRED_MARKERS:
        add("marker:" + marker.decode(errors="replace")[:48], marker in data,
            "present" if marker in data else "MISSING")
    for marker in FORBIDDEN_MARKERS:
        present = marker in data
        add("forbidden:" + marker.decode(errors="replace")[:48], not present,
            "PRESENT (unexpected)" if present else "absent")

    return results, sha, uuid


def main():
    args = parse_args()
    data = args.kernel.read_bytes()
    outcome = check(data, args.expect_sha256)
    results, sha, uuid = outcome
    failed = [r for r in results if r["status"] != "PASS"]
    report = {
        "tool": "verify_m0_kernel",
        "kernel": str(args.kernel.resolve()),
        "bytes": len(data),
        "sha256": sha,
        "lc_uuid": uuid,
        "checks": results,
        "passed": len(results) - len(failed),
        "total": len(results),
        "status": "PASS" if not failed else "FAIL",
        "first_failure": failed[0]["check"] if failed else None,
    }
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + "\n")
    print(f"{report['status']} {report['passed']}/{report['total']} -> {args.output}")
    if failed:
        for r in failed[:5]:
            print("  FAIL", r["check"], r["detail"])
    return 0 if not failed else 1


if __name__ == "__main__":
    sys.exit(main())
