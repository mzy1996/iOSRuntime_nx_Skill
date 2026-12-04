#!/usr/bin/env python3
"""Check whether a Gameloft .pack file is a plain ZIP (what the engine expects).

The iOS Zombie Infection build opens `data.pack` through irrlicht's CZipReader,
which compares the first four bytes with "PK\\x03\\x04"; when the file is an
encrypted/repacked container instead of a ZIP the reader takes its failure path.

Usage: python tools/check_pack.py <file.pack>...
"""
import sys
import zipfile


def report(path):
    with open(path, "rb") as f:
        head = f.read(8)
    size = __import__("os").path.getsize(path)
    is_zip = head[:4] == b"PK\x03\x04"
    print(f"{path}")
    print(f"  size   : {size} bytes")
    print(f"  header : {head.hex()} ({head[:4]!r})")
    if is_zip:
        print("  verdict: ZIP - the engine can open it")
        try:
            with zipfile.ZipFile(path) as z:
                names = z.namelist()
            print(f"  entries: {len(names)} (first: {names[:3]})")
        except Exception as exc:
            print(f"  zip error: {exc}")
    else:
        print("  verdict: NOT a ZIP - encrypted or repacked container")
    return is_zip


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    results = [report(p) for p in sys.argv[1:]]
    ok = all(results)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
