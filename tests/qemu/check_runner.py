#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Tests for the test runner: it must FAIL, for the right reason, when the
kernel hangs or triple-faults, when a run that otherwise passes prints
a line it was told to reject, when the prompt it is to type after never
appears, when a test fails (and report that failure in full, on the
screen too), when a halted kernel's screen never shows what it must, and
when a halted kernel had panicked; and it must refuse to run under KVM on
a host without /dev/kvm. A runner that cannot fail proves nothing.

  check_runner.py --hang-image H --triplefault-image T --clean-image C \
                  --planted-image F --panic-image P --log-dir DIR
"""

import argparse
import subprocess
import sys
from pathlib import Path

RUNNER = Path(__file__).with_name("run_tests.py")


def expect_failure(image: Path, log_dir: Path, reasons: list[str], extra: list[str],
                   forbidden: tuple[str, ...] = ()) -> bool:
    """The run must FAIL giving every one of `reasons`, and none of `forbidden`."""
    proc = subprocess.run([sys.executable, str(RUNNER), "--image", str(image), "--log-dir",
                           str(log_dir), *extra], capture_output=True, text=True)
    out = proc.stdout + proc.stderr
    problems = out[out.rfind("\nFAIL "):]  # the verdict and its reasons, after the echoed run
    ok = (proc.returncode != 0 and problems.startswith("\nFAIL ")
          and all(r in problems for r in reasons) and not any(f in problems for f in forbidden))
    print(f"{'PASS' if ok else 'FAIL'} runner rejects {image.name}: expected "
          + ", ".join(f"'{r}'" for r in reasons))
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


def pure_checks() -> bool:
    """The runner's decisions that need no QEMU, on inputs no correct kernel produces."""
    sys.path.insert(0, str(RUNNER.parent))
    import run_tests as r

    ok_line = "ok 1 - a\nnot ok 2 - b\nok 3 - c # SKIP why\n"
    results = r.parse_tap(ok_line.splitlines())[1]
    first = "# ktest: first failure: b: x.c:1: no\n"
    checks = {
        "a screen still changing has not halted": not r.halted_showing("a", "a\nb", ["a"]),
        "a screen that held still has": r.halted_showing("a\nb", "a\nb", ["a"]),
        "a summary that miscounts is caught": r.summary_problem(
            ok_line + "# ktest: FAIL: 2 passed, 0 skipped, 1 failed, of 3\n" + first,
            results, 3) is not None,
        "a summary missing the first failure is caught": r.summary_problem(
            ok_line + "# ktest: FAIL: 1 passed, 1 skipped, 1 failed, of 3\n", results, 3)
        is not None,
        "a right summary passes": r.summary_problem(
            ok_line + "# ktest: FAIL: 1 passed, 1 skipped, 1 failed, of 3\n" + first,
            results, 3) is None,
        "--usb boots from a USB stick, and only from it": (
            lambda cmd: "usb-storage,drive=stick,bootindex=0" in cmd
            and not any("if=ide" in a for a in cmd))(
            r.qemu_command(Path("x.img"), "128M", [], [], usb=True)),
    }
    for name, good in checks.items():
        print(f"{'PASS' if good else 'FAIL'} runner: {name}")
    return all(checks.values())


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--hang-image", type=Path, required=True)
    ap.add_argument("--triplefault-image", type=Path, required=True)
    ap.add_argument("--clean-image", type=Path, required=True,
                    help="an image whose run passes and prints 'init exited with status 0'")
    ap.add_argument("--planted-image", type=Path, required=True,
                    help="a ktest image whose planted_failure_when_asked test fails")
    ap.add_argument("--panic-image", type=Path, required=True,
                    help="an image whose kernel panics with the screen up, ending 'end of panic'")
    ap.add_argument("--log-dir", type=Path, required=True)
    args = ap.parse_args()

    planted = "planted_failure_when_asked, planted_interrupts_left_off_when_asked"
    first = "planted_failure_when_asked"
    summary_problems = ("summary", "screen does not show", "timed out")
    results = [
        pure_checks(),
        kvm_missing_is_an_error(),
        expect_failure(args.hang_image, args.log_dir, ["timed out"],
                       ["--no-tap", "--timeout", "5"]),
        expect_failure(args.triplefault_image, args.log_dir, ["crash or triple fault"],
                       ["--no-tap"]),
        expect_failure(args.clean_image, args.log_dir, ["output matches rejected"],
                       ["--no-tap", "--log-suffix", "reject", "--reject",
                        "init exited with status 0"]),
        expect_failure(args.clean_image, args.log_dir, ["never appeared"],
                       ["--no-tap", "--log-suffix", "noprompt", "--timeout", "10",
                        "--type-after", "^NEVER$", "--type", "x"]),
        # A failing test, with and without the exit device: the summary's counts and first
        # failure must agree with TAP (else the runner says "summary"), and show on screen.
        expect_failure(args.planted_image, args.log_dir,
                       ["kernel reported failure", f"failed tests: {planted}"],
                       ["--skips", "8"], forbidden=summary_problems),
        expect_failure(args.planted_image, args.log_dir, [f"failed tests: {planted}"],
                       ["--skips", "8", "--log-suffix", "noexit", "--without", "exit-device",
                        "--screen-expect",
                        "^# ktest: FAIL: [0-9]+ passed, 8 skipped, 2 failed, of [0-9]+$",
                        "--screen-expect", f"^# ktest: first failure: {first}: "
                        r"tests/kernel/test_boot\.c:[0-9]+: 1 \+ 1 == 3: 0x2 != 0x3$",
                        "--screen-expect", "^# ktest: done, halted"],
                       forbidden=summary_problems),
        expect_failure(args.clean_image, args.log_dir, ["timed out", "screen does not show"],
                       ["--no-tap", "--log-suffix", "noscreen", "--timeout", "10",
                        "--without", "exit-device", "--screen-expect", "^NEVER$"]),
        expect_failure(args.panic_image, args.log_dir, ["the kernel panicked"],
                       ["--no-tap", "--log-suffix", "noexit", "--without", "exit-device",
                        "--screen-expect", "end of panic"]),
    ]
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
