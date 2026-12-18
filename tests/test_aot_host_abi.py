import platform
import shutil
import subprocess
from pathlib import Path

import pytest


def test_aot_host_abi(tmp_path):
    clang = shutil.which("clang")
    if not clang or platform.machine() != "x86_64" or platform.system() != "Linux":
        pytest.skip("Linux x86-64 and Clang required")
    root = Path(__file__).resolve().parents[1]
    exe = tmp_path / "abi-test"
    subprocess.run([clang, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-pthread", "-ffunction-sections", "-fdata-sections",
                    "-Wl,--gc-sections", "-Isrc", "tests/test_aot_host_abi.c",
                    "-o", str(exe)], cwd=root, check=True)
    result = subprocess.run([str(exe)], text=True, capture_output=True, timeout=10)
    assert result.returncode == 0, result.stdout + result.stderr
    assert "PASS: AOT SysV and Microsoft x64 host calls" in result.stdout
