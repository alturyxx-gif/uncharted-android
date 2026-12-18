"""Execute the shared ARM64 host bridge under user-mode QEMU if available."""
import os
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]


def test_arm64_host_call(tmp_path):
    qemu = os.getenv("AOT_QEMU") or shutil.which("qemu-aarch64") or shutil.which("qemu-aarch64-static")
    clang = shutil.which("clang++")
    if not qemu or not clang:
        pytest.skip("AArch64 QEMU and Clang are needed")
    exe = tmp_path / "arm64-host-call"
    subprocess.run([clang, "--target=aarch64-linux-gnu", "-fuse-ld=lld", "-std=c++20", "-O2",
                    "-ffreestanding", "-fno-stack-protector", "-fno-exceptions", "-fno-rtti",
                    "-nostdlib", "-static", "-Wl,-e,_start", str(ROOT / "tests/test_aot_arm64_host.cpp"),
                    str(ROOT / "src/aot/arm64_host_call.cpp"), "-o", str(exe)], check=True)
    subprocess.run([qemu, str(exe)], check=True)
