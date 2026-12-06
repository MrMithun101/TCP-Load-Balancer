#!/usr/bin/env python3
"""Package an explicit source allowlist, excluding credentials, state, and binaries."""
import argparse
import gzip
import hashlib
from pathlib import Path
import tarfile
ROOT = Path(__file__).resolve().parents[1]


def package(output):
    files = [ROOT / name for name in ("CMakeLists.txt", "Makefile", "Dockerfile", ".dockerignore")]
    files += list(ROOT.glob("*.cpp")) + list(ROOT.glob("*.h"))
    for directory in ("tools", "tests", "monitoring", "deploy"):
        files += [p for p in (ROOT / directory).rglob("*") if p.is_file() and "__pycache__" not in p.parts and p.suffix != ".pyc"]
    output.parent.mkdir(parents=True, exist_ok=True)
    with output.open("wb") as raw, gzip.GzipFile(fileobj=raw, mode="wb", filename="", mtime=0) as zipped:
        with tarfile.open(fileobj=zipped, mode="w") as archive:
            for path in sorted(set(files)):
                if path.is_symlink():
                    raise ValueError(f"refusing to package a symlink: {path}")
                info = archive.gettarinfo(str(path), str(path.relative_to(ROOT)))
                info.uid = info.gid = info.mtime = 0
                info.uname = info.gname = ""
                info.mode = 0o644
                with path.open("rb") as source:
                    archive.addfile(info, source)
    digest = hashlib.sha256(output.read_bytes()).hexdigest()
    output.with_suffix(output.suffix + ".sha256").write_text(digest + "\n")
    return digest


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=Path("out/release.tgz"))
    args = parser.parse_args()
    print(package(args.output))
