#!/usr/bin/env python3
"""Self-made disguise samples for content detection and extraction.

No user files are read. RAR payloads are not created here: this environment
has no RAR encoder. RAR signature checks live in test_archive_detect.cpp.
"""

import io
import shutil
import struct
import subprocess
import tempfile
import zipfile
import zlib
from pathlib import Path


SEVEN = shutil.which("7z")
TOOL = Path("/tmp/detect_tool")
PASSWORD = "secret"


def run(args, check=True):
    completed = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if check and completed.returncode != 0:
        raise RuntimeError(completed.stdout.decode("utf-8", "replace"))
    return completed


def detect(path):
    completed = run([str(TOOL), str(path)], check=False)
    text = completed.stdout.decode("utf-8", "replace").strip()
    if not text or text == "NONE":
        return []
    found = []
    for line in text.splitlines():
        kind, rest = line.split(" ", 1)
        fields = dict(part.split("=", 1) for part in rest.split())
        found.append((kind, int(fields["offset"]), int(fields["length"]), int(fields["score"])))
    return found


def classify(text, entries=False):
    path = Path(tempfile.mkstemp(suffix=".txt")[1])
    path.write_bytes(text if isinstance(text, bytes) else text.encode("utf-8"))
    args = [str(TOOL), "--classify", str(path)]
    if entries:
        args.append("entries")
    try:
        return run(args, check=False).stdout.decode().strip()
    finally:
        path.unlink(missing_ok=True)


def box(kind, payload):
    return struct.pack(">I", 8 + len(payload)) + kind + payload


def chunk(tag, data):
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)


def shells():
    ihdr = struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IEND", b"")
    gif = b"GIF89a" + struct.pack("<HHBBB", 1, 1, 0, 0, 0) + b"\x3b"
    webp_body = b"WEBPVP8 " + struct.pack("<I", 4) + b"\x00\x00\x00\x00"
    webp = b"RIFF" + struct.pack("<I", len(webp_body)) + webp_body
    wav_body = b"WAVE" + b"fmt " + struct.pack("<IHHIIHH", 16, 1, 1, 8000, 8000, 1, 8) + b"data" + struct.pack("<I", 0)
    wav = b"RIFF" + struct.pack("<I", len(wav_body)) + wav_body
    avi_body = b"AVI " + b"LIST" + struct.pack("<I", 4) + b"hdrl"
    avi = b"RIFF" + struct.pack("<I", len(avi_body)) + avi_body
    bmp = b"BM" + struct.pack("<IHHI", 54, 0, 0, 54) + b"\x28" + b"\x00" * 39
    ebml = bytes.fromhex("1a45dfa384") + b"\x00\x00\x00\x00"
    pdf = b"%PDF-1.4\n1 0 obj<<>>endobj\ntrailer<<>>\n%%EOF\n"
    office = io.BytesIO()
    with zipfile.ZipFile(office, "w", compression=zipfile.ZIP_STORED) as archive:
        archive.writestr("[Content_Types].xml", "<Types></Types>")
    return {
        "jpeg": b"\xff\xd8\xff\xd9",
        "png": png,
        "gif": gif,
        "webp": webp,
        "bmp": bmp,
        "mp4": box(b"ftyp", b"isom\x00\x00\x00\x00mp41") + box(b"free", b"\x00" * 4),
        "mov": box(b"ftyp", b"qt  \x00\x00\x00\x00qt  "),
        "mkv": ebml,
        "avi": avi,
        "wav": wav,
        "pdf": pdf,
        "exe": b"MZ" + b"\x00" * 30,
        "text": b"sample prefix, not an archive\n",
        "ooxml": office.getvalue(),
    }


def make_archives(root: Path):
    note = root / "note.txt"
    note.write_text("payload-ok\n", encoding="utf-8")
    stored = root / "stored.zip"
    with zipfile.ZipFile(stored, "w", compression=zipfile.ZIP_STORED) as archive:
        archive.write(note, "note.txt")
    aes = root / "aes.zip"
    run([SEVEN, "a", "-y", "-bd", "-tzip", "-mem=AES256", f"-p{PASSWORD}", str(aes), str(note)])
    crypto = root / "crypto.zip"
    run([SEVEN, "a", "-y", "-bd", "-tzip", f"-p{PASSWORD}", str(crypto), str(note)])
    seven = root / "secret.7z"
    run([SEVEN, "a", "-y", "-bd", "-mhe=on", f"-p{PASSWORD}", str(seven), str(note)])
    return {
        "stored-zip": (stored.read_bytes(), "ZIP", ""),
        "aes-zip": (aes.read_bytes(), "ZIP", PASSWORD),
        "zipcrypto": (crypto.read_bytes(), "ZIP", PASSWORD),
        "7z-encrypted-headers": (seven.read_bytes(), "7Z", PASSWORD),
    }


def carve_test(wrapped, dest, password):
    found = detect(wrapped)
    if not found:
        raise AssertionError(f"no archive in {wrapped.name}")
    kind, offset, length, _score = found[0]
    data = wrapped.read_bytes()
    payload = data[offset:offset + length] if length else data[offset:]
    carved = dest / f"carved-{kind.lower()}"
    carved.write_bytes(payload)
    args = [SEVEN, "t", "-y", "-bd", f"-p{password}", str(carved)]
    completed = run(args, check=False)
    return kind, offset, completed.returncode == 0, completed.stdout.decode("utf-8", "replace")


def main():
    if not SEVEN:
        raise SystemExit("7-Zip is required")
    if not TOOL.exists():
        raise SystemExit("detect_tool is not built")
    results = []
    with tempfile.TemporaryDirectory(prefix="au-matrix-") as temp:
        root = Path(temp)
        shell_bytes = shells()
        archives = make_archives(root)
        plain = root / "plain.mp4"
        plain.write_bytes(shell_bytes["mp4"])
        plain_found = detect(plain)
        results.append(("plain-mp4", "NONE" if not plain_found else plain_found[0][0], not plain_found))

        for shell_name, prefix in shell_bytes.items():
            for archive_name, (payload, kind, password) in archives.items():
                wrapped = root / f"{shell_name}-{archive_name}.bin"
                wrapped.write_bytes(prefix + payload)
                found = detect(wrapped)
                ok = bool(found) and found[0][0] == kind and found[0][1] == len(prefix)
                extracted = False
                if ok:
                    got_kind, offset, extracted, output = carve_test(wrapped, root, password)
                    ok = extracted and got_kind == kind and offset == len(prefix)
                    if not ok:
                        results.append((f"{shell_name}+{archive_name}", "extract-fail", False))
                        continue
                results.append((f"{shell_name}+{archive_name}", kind if ok else "miss", ok))

        # Three disguised layers, each with its own password.
        inner_note = root / "inner.txt"
        inner_note.write_text("layer-3\n", encoding="utf-8")
        layer3 = root / "layer3.zip"
        run([SEVEN, "a", "-y", "-bd", "-tzip", "-mem=AES256", "-pC-pass", str(layer3), str(inner_note)])
        layer3_png = root / "layer3.png"
        layer3_png.write_bytes(shell_bytes["png"] + layer3.read_bytes())
        layer2 = root / "layer2.7z"
        run([SEVEN, "a", "-y", "-bd", "-mhe=on", "-pB-pass", str(layer2), str(layer3_png)])
        layer2_mp4 = root / "layer2.mp4"
        layer2_mp4.write_bytes(shell_bytes["mp4"] + layer2.read_bytes())
        layer1 = root / "layer1.zip"
        run([SEVEN, "a", "-y", "-bd", "-tzip", "-pA-pass", str(layer1), str(layer2_mp4)])
        current = root / "layer1.jpg"
        current.write_bytes(shell_bytes["jpeg"] + layer1.read_bytes())
        passwords = ["A-pass", "nope", "B-pass", "C-pass", ""]
        opened = []
        for depth, expected in enumerate(["A-pass", "B-pass", "C-pass"], start=1):
            found = detect(current)
            if not found:
                results.append((f"layer-{depth}", "not-detected", False))
                break
            _kind, offset, length, _score = found[0]
            payload = current.read_bytes()[offset:offset + length]
            carved = root / f"layer-{depth}-carved"
            carved.write_bytes(payload)
            if passwords[0] != expected:
                passwords.remove(expected)
                passwords.insert(0, expected)
            dest = root / f"out-{depth}"
            dest.mkdir()
            completed = run([SEVEN, "x", "-y", "-bd", f"-p{passwords[0]}", f"-o{dest}", str(carved)], check=False)
            opened.append(completed.returncode == 0 and passwords[0] == expected)
            nxt = next(dest.rglob("*"), None)
            files = [path for path in dest.rglob("*") if path.is_file()]
            if not files:
                results.append((f"layer-{depth}", "empty", False))
                break
            current = files[0]
        results.append(("multi-layer-3", "promoted-passwords", all(opened) and len(opened) == 3))

        split = root / "split"
        split.mkdir()
        blob = root / "blob.txt"
        blob.write_text("x" * 3000, encoding="utf-8")
        run([SEVEN, "a", "-y", "-bd", "-v1000b", str(split / "pack.7z"), str(blob)])
        names = sorted(path.name for path in split.iterdir())
        first = next(name for name in names if name.endswith(".001"))
        stem = first.rsplit(".", 1)[0]
        listed = [stem + ".001.mp4", stem + ".003.mp4"]
        list_path = root / "volumes.txt"
        list_path.write_text("\n".join(listed), encoding="utf-8")
        volume = run([str(TOOL), "--volumes", str(list_path), listed[0]], check=False)
        volume_text = volume.stdout.decode().strip()
        results.append(("split-disguised-gap", volume_text, "segmented" in volume_text and "missing=1" in volume_text))

        corrupt = root / "corrupt.7z"
        raw = bytearray((root / "secret.7z").read_bytes())
        raw[-3] ^= 0x5A
        corrupt.write_bytes(raw)
        corrupt_detect = detect(corrupt)
        test = run([SEVEN, "t", "-y", "-bd", f"-p{PASSWORD}", str(corrupt)], check=False)
        verdict = classify(test.stdout)
        results.append(("corrupt-7z-not-password", verdict, verdict != "wrong-password" and bool(corrupt_detect)))

        wrong = run([SEVEN, "t", "-y", "-bd", "-pnot-the-password", str(root / "aes.zip")], check=False)
        wrong_verdict = classify(wrong.stdout)
        results.append(("wrong-password", wrong_verdict, wrong_verdict == "wrong-password"))

        open_text = "ERROR: Cannot open archive (0xa0000058)\n"
        results.append(("open-not-password", classify(open_text), classify(open_text) == "open-format"))

        def rewrite_absolute(blob, prefix_len):
            data = bytearray(blob)
            eocd = data.rfind(b"PK\x05\x06")
            cd_off = int.from_bytes(data[eocd + 16:eocd + 20], "little")
            cd_size = int.from_bytes(data[eocd + 12:eocd + 16], "little")
            data[eocd + 16:eocd + 20] = (cd_off + prefix_len).to_bytes(4, "little")
            pos = cd_off
            end = cd_off + cd_size
            while pos + 46 <= end and data[pos:pos + 4] == b"PK\x01\x02":
                local = int.from_bytes(data[pos + 42:pos + 46], "little")
                data[pos + 42:pos + 46] = (local + prefix_len).to_bytes(4, "little")
                name_len = int.from_bytes(data[pos + 28:pos + 30], "little")
                extra_len = int.from_bytes(data[pos + 30:pos + 32], "little")
                comment_len = int.from_bytes(data[pos + 32:pos + 34], "little")
                pos += 46 + name_len + extra_len + comment_len
            return bytes(data)

        for shell_name in ("mp4", "jpeg", "png"):
            prefix = shell_bytes[shell_name]
            for archive_name in ("stored-zip", "aes-zip", "zipcrypto"):
                payload, kind, password = archives[archive_name]
                wrapped = root / f"abs-{shell_name}-{archive_name}.bin"
                wrapped.write_bytes(prefix + rewrite_absolute(payload, len(prefix)))
                found = detect(wrapped)
                text = run([str(TOOL), str(wrapped)], check=False).stdout.decode("utf-8", "replace")
                ok = bool(found) and found[0][0] == kind and found[0][1] == len(prefix) and "carve=yes" in text
                if ok:
                    _k, _o, extracted, _out = carve_test(wrapped, root, password)
                    ok = extracted
                results.append((f"absolute-{shell_name}+{archive_name}", kind if ok else "miss", ok))

        inner = root / "inner-note.txt"
        inner.write_text("inner-ok\n", encoding="utf-8")
        inner_zip = root / "inner-stored.zip"
        with zipfile.ZipFile(inner_zip, "w", compression=zipfile.ZIP_STORED) as archive:
            archive.write(inner, "inner-note.txt")
        disguised_inner = root / "hidden.bin"
        disguised_inner.write_bytes(shell_bytes["png"] + inner_zip.read_bytes())
        outer_zip = root / "outer-abs.zip"
        run([SEVEN, "a", "-y", "-bd", "-tzip", "-mem=AES256", "-pouter", str(outer_zip), str(disguised_inner)])
        two = root / "two-layer.mp4"
        two.write_bytes(shell_bytes["mp4"] + rewrite_absolute(outer_zip.read_bytes(), len(shell_bytes["mp4"])))
        found = detect(two)
        layer_ok = bool(found) and found[0][1] == len(shell_bytes["mp4"])
        if layer_ok:
            payload = two.read_bytes()[found[0][1]:found[0][1] + found[0][2]]
            carved = root / "two-carved.zip"
            carved.write_bytes(payload)
            extracted_dir = root / "two-out"
            extracted_dir.mkdir()
            completed = run([SEVEN, "x", "-y", "-bd", "-pouter", f"-o{extracted_dir}", str(carved)], check=False)
            layer_ok = completed.returncode == 0
            if layer_ok:
                inner_file = next(extracted_dir.rglob("hidden.bin"))
                inner_found = detect(inner_file)
                layer_ok = bool(inner_found) and inner_found[0][0] == "ZIP" and inner_found[0][1] == len(shell_bytes["png"])
        results.append(("absolute-two-layer", "inner-disguised", layer_ok))

    failed = [item for item in results if not item[2]]
    for name, detail, ok in results:
        print(f"{'PASS' if ok else 'FAIL'}  {name}  {detail}")
    print(f"{len(results) - len(failed)} passed, {len(failed)} failed, {len(results)} total")
    if failed:
        raise SystemExit(1)
    print("PASS: disguise matrix")


if __name__ == "__main__":
    main()
