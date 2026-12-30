#!/usr/bin/env python3
"""Offline release signer. Requires Python 3 and OpenSSL 3.x on the PC."""
import argparse
import hashlib
from pathlib import Path
import re
import subprocess
import tempfile

SIZE = 5242880
MODEL = "LSC_AK3918AV130"
VERSION = re.compile(r"(?:0|[1-9][0-9]{0,8})\.(?:0|[1-9][0-9]{0,8})\.(?:0|[1-9][0-9]{0,8})\Z")
DER_PREFIX = bytes.fromhex("302a300506032b6570032100")

def openssl(*args):
    return subprocess.check_output(["openssl", *map(str, args)])

def raw_public_key(key):
    der = openssl("pkey", "-in", key, "-pubout", "-outform", "DER")
    if len(der) != len(DER_PREFIX) + 32 or not der.startswith(DER_PREFIX):
        raise SystemExit("Expected an Ed25519 key")
    return der[len(DER_PREFIX):]

def public_header(key, output):
    pub = raw_public_key(key)
    output.write_text(
        "/* Public release verification key. Safe to commit. */\n"
        "#pragma once\n#include <stdint.h>\n"
        "static const uint8_t ota_public_key[32] = {\n    "
        + ", ".join(f"0x{x:02x}" for x in pub)
        + "\n};\n", encoding="ascii"
    )
    print("Public key:", pub.hex())
    print(output)

def sign(key, image, version):
    if not VERSION.fullmatch(version):
        raise SystemExit("Version must be numeric major.minor.patch, no v prefix")
    raw_public_key(key)
    if image.stat().st_size != SIZE:
        raise SystemExit(f"Expected exactly {SIZE} bytes")
    digest = hashlib.sha512()
    with image.open("rb") as f:
        if f.read(4) != b"hsqs":
            raise SystemExit("Expected little-endian SquashFS")
        f.seek(0)
        for chunk in iter(lambda: f.read(65536), b""):
            digest.update(chunk)
    manifest = (
        f"LSC-OTA-1\nmodel={MODEL}\nversion={version}\n"
        f"size={SIZE}\nsha512={digest.hexdigest()}\n"
    ).encode("ascii")
    with tempfile.TemporaryDirectory() as d:
        path = Path(d) / "manifest"
        path.write_bytes(manifest)
        sig = openssl("pkeyutl", "-sign", "-rawin", "-inkey", key, "-in", path)
    if len(sig) != 64:
        raise SystemExit("Expected a 64-byte Ed25519 signature")
    out = Path(str(image) + ".manifest.signed")
    out.write_bytes(sig + manifest)
    print(manifest.decode(), end="")
    print("Signed manifest:", out)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    pub = sub.add_parser("public-key")
    pub.add_argument("--key", required=True, type=Path)
    pub.add_argument("--output", type=Path, default=Path("ota_public_key.h"))
    release = sub.add_parser("sign")
    release.add_argument("--key", required=True, type=Path)
    release.add_argument("--version", required=True)
    release.add_argument("image", type=Path)
    a = parser.parse_args()
    if a.command == "public-key":
        public_header(a.key, a.output)
    else:
        sign(a.key, a.image, a.version)

if __name__ == "__main__":
    main()
