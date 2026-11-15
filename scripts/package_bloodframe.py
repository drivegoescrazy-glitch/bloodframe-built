#!/usr/bin/env python3
"""Package an ARM64 Bloodframe build, STL, headers, smoke test, verified model and all licences."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parent.parent


def package(library: Path, ndk: Path, model_release: Path, output: Path, smoke: Path | None) -> None:
    data = library.read_bytes()
    if len(data) < 64 or data[:5] != b"\x7fELF\x02" or int.from_bytes(data[18:20], "little") != 183:
        raise ValueError("Expected an Android ARM64 ELF64 shared library")
    toolchains = [p for p in (ndk / "toolchains/llvm/prebuilt").iterdir() if p.is_dir()]
    if len(toolchains) != 1:
        raise ValueError("Expected one NDK host toolchain")
    toolchain = toolchains[0]
    strip = toolchain / ("bin/llvm-strip.exe" if toolchain.name.startswith("windows") else "bin/llvm-strip")
    pin = json.loads((ROOT / "mako/release.json").read_text())
    files = {}
    for name, digest in pin["files"].items():
        source = model_release / name
        if hashlib.sha256(source.read_bytes()).hexdigest() != digest:
            raise ValueError(f"Unverified model file: {name}")
        files["mako-fg/" + name] = source
    files.update({
        "lib/arm64-v8a/libc++_shared.so": toolchain / "sysroot/usr/lib/aarch64-linux-android/libc++_shared.so",
        "include/bb_lsfg.h": ROOT / "android/bb_lsfg.h",
        "licenses/bloodframe.LICENSE.md": ROOT / "LICENSE.md",
        "licenses/dxbc.LICENSE.md": ROOT / "thirdparty/dxbc/LICENSE.md",
        "licenses/pe-parse.LICENSE": ROOT / "thirdparty/pe-parse/LICENSE",
        "licenses/volk.LICENSE.md": ROOT / "thirdparty/volk/LICENSE.md",
        "licenses/NDK-NOTICE": ndk / "NOTICE",
        "README.md": ROOT / "docs/MAKO_FG_ANDROID.md",
    })
    if smoke:
        files["bin/arm64-v8a/bloodframe-mako-smoke"] = smoke
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as temp:
        stripped = Path(temp) / "libbloodframe.so"
        subprocess.run([str(strip), "--strip-debug", "-o", str(stripped), str(library)], check=True)
        files["lib/arm64-v8a/libbloodframe.so"] = stripped
        with zipfile.ZipFile(output, "w", zipfile.ZIP_DEFLATED) as archive:
            manifest = {"version": "2.0.0-experimental", "official_mako_runtime": False,
                        "model": pin, "files": {}}
            for name, source in sorted(files.items()):
                content = source.read_bytes()
                manifest["files"][name] = hashlib.sha256(content).hexdigest()
                archive.writestr(name, content)
            archive.writestr("MANIFEST.json", json.dumps(manifest, indent=2) + "\n")
    print(f"Packaged {output} ({output.stat().st_size} bytes)")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--library", type=Path, required=True)
    parser.add_argument("--ndk", type=Path, required=True)
    parser.add_argument("--model-release", type=Path, default=ROOT / "out/mako-fg")
    parser.add_argument("--out", type=Path, default=ROOT / "out/Bloodframe-2.0.0-experimental-android-arm64.zip")
    parser.add_argument("--smoke", type=Path)
    args = parser.parse_args()
    package(args.library.resolve(), args.ndk.resolve(), args.model_release.resolve(), args.out.resolve(), args.smoke.resolve() if args.smoke else None)
