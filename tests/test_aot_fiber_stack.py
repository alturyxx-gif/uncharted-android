import shutil
import subprocess
from pathlib import Path

import pytest


def test_aot_fiber_stack(tmp_path):
    clang = shutil.which("clang")
    clangxx = shutil.which("clang++")
    if not clang or not clangxx:
        pytest.skip("Clang C and C++ are required")
    root = Path(__file__).resolve().parents[1]
    obj = tmp_path / "fiber.o"
    exe = tmp_path / "fiber-test"
    subprocess.run([clang, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-pthread", "-I.", "-Isrc", "-c", "src/runtime_fiber.c",
                    "-o", str(obj)], cwd=root, check=True)
    subprocess.run([clangxx, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-pthread", "-I.", "-Isrc", "tests/test_aot_fiber_stack.cpp",
                    str(obj), "-ldl", "-o", str(exe)], cwd=root, check=True)
    result = subprocess.run([str(exe)], text=True, capture_output=True, timeout=10)
    assert result.returncode == 0, result.stdout + result.stderr
    assert "PASS: AOT host-call arguments on active fiber stacks" in result.stdout
