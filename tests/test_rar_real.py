#!/usr/bin/env python3
"""Real RARLAB fixtures. The rar binary stays outside the repository."""

import os
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path


RAR = os.environ.get("RAR_BIN", "/tmp/rar/rar")
SEVEN = shutil.which("7z")
TOOL = Path("/tmp/detect_tool")
PASSWORD = "secret"
UNICODE_PASSWORD = "測試123"


def run(args, check=True):
    completed = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if check and completed.returncode != 0:
        raise RuntimeError(args[0] + " failed\n" + completed.stdout.decode("utf-8", "replace"))
    return completed


def detect(path):
    text = run([str(TOOL), str(path)], check=False).stdout.decode("utf-8", "replace").strip()
    if not text or text == "NONE":
        return []
    found = []
    for line in text.splitlines():
        kind, rest = line.split(" ", 1)
        fields = dict(part.split("=", 1) for part in rest.split())
        found.append((kind, int(fields["offset"]), fields.get("carve", "")))
    return found


def mp4_prefix():
    payload = b"isom\x00\x00\x00\x00mp41"
    return struct.pack(">I", 8 + len(payload)) + b"ftyp" + payload


def jpeg_prefix():
    return b"\xff\xd8\xff\xd9"


def main():
    if not Path(RAR).exists() or not SEVEN or not TOOL.exists():
        raise SystemExit("rar, 7z, and detect_tool are required")
    results = []
    with tempfile.TemporaryDirectory(prefix="au-rar-") as temp:
        root = Path(temp)
        note = root / "note.txt"
        note.write_text("rar-ok\n", encoding="utf-8")
        extra = root / "more.txt"
        extra.write_text("second\n", encoding="utf-8")

        variants = {
            "qo": ["-qo+", "-m0"],
            "htb": ["-htb", "-m0"],
            "data-password": ["-p" + PASSWORD, "-m0"],
            "header-password": ["-hp" + PASSWORD, "-m0"],
            "unicode-password": ["-p" + UNICODE_PASSWORD, "-m0"],
            "solid": ["-s", "-m1"],
            "recovery": ["-rr3", "-m0"],
            "dictionary": ["-md64m", "-m0"],
        }
        for name, switches in variants.items():
            archive = root / f"{name}.rar"
            run([RAR, "a", "-y", "-ep", "-inul", *switches, str(archive), str(note), str(extra)])
            found = detect(archive)
            ok = bool(found) and found[0][0] == "RAR" and found[0][1] == 0 and found[0][2] == "no"
            results.append((f"rar5-{name}", "offset0-no-carve" if ok else str(found), ok))

        for shell_name, prefix in (("mp4", mp4_prefix()), ("jpeg", jpeg_prefix())):
            plain = (root / "qo.rar").read_bytes()
            host = root / f"host-{shell_name}.bin"
            host.write_bytes(prefix + plain)
            found = detect(host)
            ok = bool(found) and found[0][0] == "RAR" and found[0][1] == len(prefix) and found[0][2] == "yes"
            if ok:
                carved = root / f"carved-{shell_name}.rar"
                data = host.read_bytes()
                carved.write_bytes(data[found[0][1]:])
                tested = run([SEVEN, "t", "-y", "-bd", str(carved)], check=False)
                ok = tested.returncode == 0
            results.append((f"{shell_name}+rar5", "carved" if ok else "miss", ok))

        volume_dir = root / "vols"
        volume_dir.mkdir()
        blob = root / "blob.bin"
        blob.write_bytes(b"v" * 4000)
        run([RAR, "a", "-y", "-ep", "-m0", "-v200b", "-inul", str(volume_dir / "set.rar"), str(blob)])
        parts = sorted(volume_dir.glob("*.rar"))
        volume_ok = len(parts) >= 2 and all(detect(part) and detect(part)[0][0] == "RAR" for part in parts)
        results.append(("rar5-volumes", f"parts={len(parts)}", volume_ok))

        right = run([SEVEN, "t", "-y", "-bd", "-p" + UNICODE_PASSWORD, str(root / "unicode-password.rar")], check=False)
        wrong = run([SEVEN, "t", "-y", "-bd", "-pnot-the-password", str(root / "unicode-password.rar")], check=False)
        results.append(("unicode-password-7z", "accepted", right.returncode == 0 and wrong.returncode != 0))

        headers = run([SEVEN, "t", "-y", "-bd", "-p" + PASSWORD, str(root / "header-password.rar")], check=False)
        headers_wrong = run([SEVEN, "t", "-y", "-bd", "-pwrong", str(root / "header-password.rar")], check=False)
        results.append(("encrypted-headers-7z", "password-checked", headers.returncode == 0 and headers_wrong.returncode != 0))

    failed = [item for item in results if not item[2]]
    for name, detail, ok in results:
        print(f"{'PASS' if ok else 'FAIL'}  {name}  {detail}")
    print(f"{len(results) - len(failed)} passed, {len(failed)} failed, {len(results)} total")
    if failed:
        raise SystemExit(1)
    print("PASS: real rar fixtures")
    print("NOTE: this RAR 7.12 build rejects -ma4, so RAR4 coverage is the synthetic main-header test.")


if __name__ == "__main__":
    main()
