#!/usr/bin/env python3
"""Freeze the audited Pearl firmware as a loader resource, without patching it."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil

ROOT = Path(__file__).resolve().parents[1]
EXPECTED = "de22d2fc06bc8a859968499a6e609c27fe838be062bf5c97d92ea9f904f7229a"


def validate(path):
    blob = path.read_bytes()
    if len(blob) != 258048 or hashlib.sha256(blob).hexdigest() != EXPECTED:
        raise ValueError("firmware does not match the audited Pearl CSF image")
    spec = importlib.util.spec_from_file_location("csf", ROOT / "tools/pearl-csf-inspect.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.inspect(blob)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("firmware", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--report", type=Path)
    args = parser.parse_args()
    result = validate(args.firmware)
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(args.firmware, args.output)
    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(result, indent=2) + "\n")
    print("Audited Pearl CSF firmware:", result["bytes"], "bytes SHA256", result["sha256"])
