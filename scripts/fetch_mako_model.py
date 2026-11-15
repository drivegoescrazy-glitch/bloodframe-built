#!/usr/bin/env python3
"""Fetch the immutable MAKO-FG V1.24 model, verify SHA-256, and retain its non-commercial licence."""
import argparse
import hashlib
import json
from pathlib import Path
import urllib.request

ROOT = Path(__file__).resolve().parent.parent


def fetch(destination: Path) -> None:
    pin = json.loads((ROOT / "mako/release.json").read_text())
    base = f"https://huggingface.co/{pin['repository']}/resolve/{pin['revision']}/"
    # Verify every payload before changing the destination. A partial download is never installed.
    verified = {}
    for name, digest in pin["files"].items():
        with urllib.request.urlopen(base + name, timeout=60) as response:
            content = response.read(1 << 20)
        if hashlib.sha256(content).hexdigest() != digest:
            raise ValueError(f"MAKO-FG checksum mismatch: {name}")
        verified[name] = content
    for name, content in verified.items():
        target = destination / name
        target.parent.mkdir(parents=True, exist_ok=True)
        temporary = target.with_suffix(target.suffix + ".tmp")
        temporary.write_bytes(content)
        temporary.replace(target)
    (destination / "bloodframe-model.json").write_text(json.dumps(pin, indent=2) + "\n")
    print(f"Verified MAKO-FG {pin['version']} in {destination}")
    print("MAKO FG by Eugenio Segala; model and shaders: CC BY-NC 4.0, non-commercial only.")
    print("Bloodframe uses an independent experimental runtime; the official runtime is not included.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=ROOT / "out/mako-fg")
    args = parser.parse_args()
    fetch(args.out.resolve())
