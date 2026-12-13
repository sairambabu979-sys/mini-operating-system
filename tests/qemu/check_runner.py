#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Tests for the test runner: it must FAIL, for the right reason, when the
kernel hangs or triple-faults, when a run that otherwise passes prints
a line it was told to reject, and when the prompt it is to type after never
appears; and it must refuse to run under KVM on a host without /dev/kvm. A
runner that cannot fail proves nothing.

  check_runner.py --hang-image H --triplefault-image T --clean-image C --log-dir DIR
"""

import argparse
import subprocess
import sys
from pathlib import Path

RUNNER = Path(__file__).with_name("run_tests.py")


def expect_failure(image: Path, log_dir: Path, reason: str, extra: list[str]) -> bool:
    proc = subprocess.run([sys.executable, str(RUNNER), "--image", str(image), "--log-dir",
                           str(log_dir), "--no-tap", *extra], capture_output=True, text=True)
    out = proc.stdout + proc.stderr
    ok = proc.returncode != 0 and "FAIL" in out and reason in out
    print(f"{'PASS' if ok else 'FAIL'} runner rejects {image.name}: expected '{reason}'")
    if not ok:
        print(out)
    return ok


def kvm_missing_is_an_error() -> bool:
    """Under QEMU_ACCEL=kvm, a host without /dev/kvm must stop the run: no quiet fallback to TCG."""
    code = ("import pathlib, run_tests; run_tests.ACCEL = 'kvm'; "
            "run_tests.KVM_DEVICE = pathlib.Path('/nonexistent/kvm'); run_tests.accel_args()")
    proc = subprocess.run([sys.executable, "-c", code], cwd=RUNNER.parent, capture_output=True,
                          text=True)
    ok = proc.returncode != 0 and "no fallback to TCG" in proc.stderr
    print(f"{'PASS' if ok else 'FAIL'} runner refuses QEMU_ACCEL=kvm without /dev/kvm")
    if not ok:
        print(proc.stdout + proc.stderr)
    return ok


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--hang-image", type=Path, required=True)
    ap.add_argument("--triplefault-image", type=Path, required=True)
    ap.add_argument("--clean-image", type=Path, required=True,
                    help="an image whose run passes and prints 'init exited with status 0'")
    ap.add_argument("--log-dir", type=Path, required=True)
    args = ap.parse_args()

    results = [
        kvm_missing_is_an_error(),
        expect_failure(args.hang_image, args.log_dir, "timed out", ["--timeout", "5"]),
        expect_failure(args.triplefault_image, args.log_dir, "crash or triple fault", []),
        expect_failure(args.clean_image, args.log_dir, "output matches rejected",
                       ["--log-suffix", "reject", "--reject", "init exited with status 0"]),
        expect_failure(args.clean_image, args.log_dir, "never appeared",
                       ["--log-suffix", "noprompt", "--timeout", "10",
                        "--type-after", "^NEVER$", "--type", "x"]),
    ]
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
