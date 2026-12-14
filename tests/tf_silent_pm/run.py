# SPDX-License-Identifier: Apache-2.0
"""Direct-compile host tests for Stage 2 TF silent power-down and SDIO fast reinit."""
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.dont_write_bytecode = True


def extract_tf_pm_section(pm_source: str) -> str:
    start_marker = "#if defined(BSP_USING_SDMMC2) && defined(PKG_USING_EPD_SDCARD)"
    end_marker = "#else\nvoid board_pm_tf_clock_ensure_running(void) {}"
    norm = pm_source.replace("\r\n", "\n")
    s = norm.index(start_marker)
    e = norm.index(end_marker, s)
    body = norm[s + len(start_marker):e]
    # Strip board-only includes that host.c supplies via mock types/declarations.
    lines = []
    for line in body.splitlines():
        if line.strip().startswith("#include "):
            continue
        lines.append(line)
    return "\n".join(lines) + "\n"


def main():
    spec = importlib.util.spec_from_file_location("compiler", ROOT / "tests/reader_prefetch/cache_run.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    cc, env = mod.compiler_environment(os.environ.get("CC"))

    pm_src = (ROOT / "src/boards/board_pm.c").read_text(encoding="utf-8")
    tf_inc = extract_tf_pm_section(pm_src)

    with tempfile.TemporaryDirectory(prefix="tf-silent-pm-") as tmp:
        build = Path(tmp)
        (build / "tf_pm_prod.inc").write_text(tf_inc, encoding="utf-8")

        exe = build / ("tf_silent_pm_host.exe" if os.name == "nt" else "tf_silent_pm_host")
        includes = [build, HERE]
        sources = [HERE / "host.c"]
        if Path(cc).stem.lower() == "cl":
            cmd = [
                cc, "/nologo", "/std:c11", "/utf-8", "/W3", "/WX", "/Od", "/RTC1",
                "/D_CRT_SECURE_NO_WARNINGS",
                *(f"/I{p}" for p in includes), *map(str, sources), f"/Fe:{exe}",
            ]
        else:
            cmd = [
                cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-function", "-Wno-unused-variable",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                "-fno-omit-frame-pointer",
                *(f"-I{p}" for p in includes), *map(str, sources), "-o", str(exe),
            ]
        subprocess.run(cmd, cwd=build, env=env, check=True, timeout=60)
        subprocess.run([str(exe)], cwd=build, env=env, check=True, timeout=15)


if __name__ == "__main__":
    main()
