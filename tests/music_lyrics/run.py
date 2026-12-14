"""Compile and run the real music_lyrics.c LRC parser on the host."""
from pathlib import Path
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(ROOT / "tests/reader_prefetch"))
from cache_run import compiler_environment


def main():
    cc, env = compiler_environment(None)
    music = ROOT / "modules/music"
    with tempfile.TemporaryDirectory(prefix="music-lyrics-") as directory:
        build = Path(directory)
        exe = build / "lyrics_test.exe"
        subprocess.run(
            [cc, "/nologo", "/std:c11", "/utf-8", "/W4", "/WX", "/Od", "/RTC1",
             "/D_CRT_SECURE_NO_WARNINGS", "/DMUSIC_LYRICS_HOST_TEST",
             f"/I{music}", str(HERE / "host.c"), str(music / "music_lyrics.c"),
             f"/Fe{exe}"],
            cwd=build, env=env, check=True, timeout=60,
        )
        subprocess.run([str(exe)], cwd=build, check=True, timeout=60)


if __name__ == "__main__":
    main()
