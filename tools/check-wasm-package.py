"""Check the staged Strawfox x64 engine without running a build."""
import argparse
import hashlib
import mmap
from pathlib import Path

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--obj", type=Path, default=Path(r"C:\rw-obj"))
parser.add_argument("--package", type=Path, action="append",
                    help="Staged AppX folder. Repeat to check multiple packages.")
parser.add_argument("--all", dest="desktop", type=Path, metavar="DESKTOP_MODE_ROOT",
                    help="Check standalone, Store and integrated Release packages")
parser.add_argument("--webgpu", action="store_true",
                    help="Require WebGPU poll, batch and callback diagnostics")
args = parser.parse_args()
# The first implementation contained the scout but rejected wasm32's
# 4 GiB mapping plus guards before creating a file.
markers = (b"swap-mapped-shared", b"swap-mapped-private", b"wasm-scout: sampled=",
           b"swap-size-fallback", b"wasm_file_accessible=", b"next_batch=")
if args.webgpu:
    markers += (b"webgpu-phase:", b"batch_polls_total=", b"webgpu-completion:",
                b"until_callback_ms=", b"dispatch_ms=")


def inspect(path):
    if not path.is_file():
        print(f"MISSING {path}")
        return None, False
    with path.open("rb") as stream:
        if not path.stat().st_size:
            print(f"EMPTY {path}")
            return None, False
        with mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
            missing = [m.decode() for m in markers if data.find(m) < 0]
            digest = hashlib.sha256(data).hexdigest()
    print(f"{path}  SHA256 {digest}")
    if missing:
        print("Missing engine markers:", ", ".join(missing))
    return digest, not missing


built, ready = inspect(args.obj / "dist/bin/xul.dll")
standalone = root / "app/x64/Release/GeckoW10m/AppX"
packages = args.package or []
if args.desktop:
    packages.extend((standalone, root / "app_storebuild/x64/Release/GeckoW10m/AppX",
                     args.desktop / "factoryos-10x-shell/bin/x64/Release/AppX"))
passed = ready
for package in dict.fromkeys(packages or [standalone]):
    staged, packaged = inspect(package / "xul.dll")
    if built and staged:
        print("Same DLL" if built == staged else "Different DLLs")
    if not packaged or built != staged:
        passed = False
if not passed:
    raise SystemExit(1)
print("PASS: matching engines with the requested markers. Runtime untested.")
