#!/usr/bin/env python3
"""Package the round-trip-verified APP and optionally sign an OTA release."""
import argparse
import datetime
import hashlib
import os
from pathlib import Path
import re
import shutil
import tempfile

import ota_sign


def firmware_version(script_dir):
    header = (script_dir / "release_version.h").read_text(encoding="utf-8")
    versions = re.findall(r'^\s*#define\s+LSC_FIRMWARE_VERSION\s+"([^"]+)"\s*$',
                          header, flags=re.MULTILINE)
    if len(versions) != 1 or not ota_sign.VERSION.fullmatch(versions[0]):
        raise ValueError("Invalid LSC_FIRMWARE_VERSION in release_version.h")
    return versions[0]


def validate_key(script_dir, key):
    # Compare against the actual public key compiled into both binaries.
    header = (script_dir / "ota_public_key.h").read_text(encoding="utf-8")
    match = re.search(r'\bota_public_key\s*\[\s*32\s*\]\s*=\s*\{([^}]+)\}', header)
    if not match:
        raise ValueError("Cannot parse ota_public_key.h")
    fields = [s.strip() for s in match[1].split(",") if s.strip()]
    if len(fields) != 32 or not all(re.fullmatch(r'0x[0-9a-fA-F]{2}', s) for s in fields):
        raise ValueError("Invalid embedded public key")
    if bytes(int(s, 16) for s in fields) != ota_sign.raw_public_key(key):
        raise ValueError("Signing key does not match ota_public_key.h; refusing to sign")


def package(mode, raw, script_dir):
    version = firmware_version(script_dir)
    raw = raw.resolve(strict=True)
    size = raw.stat().st_size
    if not 96 <= size <= ota_sign.SIZE:
        raise ValueError(f"APP size {size} outside supported partition bounds")
    with raw.open("rb") as f:
        if f.read(4) != b"hsqs":
            raise ValueError("Expected little-endian SquashFS")
    if mode == "release":
        key = Path(os.environ.get("OTA_SIGN_KEY") or
                   "~/.config/lsc-ota/release-ed25519.pem").expanduser().resolve(strict=True)
        validate_key(script_dir, key)
        name = f"ak_rtsp_firmware_v{version}.squashfs"
    else:
        stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
        name = f"ak_rtsp_firmware_{stamp}.squashfs"

    output = raw.parent
    names = [name, name + ".sha256"]
    if mode == "release":
        names.append(name + ".manifest.signed")
    # Never accidentally replace a versioned release or leave a stale signature.
    reserved = set(names) | {name + ".manifest.signed"}
    for asset in reserved:
        dest = output / asset
        if dest.exists() or dest.is_symlink():
            raise ValueError(f"Asset already exists: {dest}; choose another FW_DIR")

    # Generate and verify all assets before exposing any final filenames.
    with tempfile.TemporaryDirectory(prefix=".lsc-package-", dir=output) as temp:
        staging = Path(temp)
        image = staging / name
        with raw.open("rb") as src, image.open("xb") as dst:
            shutil.copyfileobj(src, dst)
            remaining = ota_sign.SIZE - size
            if remaining < 0:
                raise ValueError("APP exceeds partition size")
            while remaining:
                n = min(remaining, 65536)
                dst.write(b"\xff" * n)
                remaining -= n
        if image.stat().st_size != ota_sign.SIZE:
            raise ValueError("Unexpected padded image size")
        digest = hashlib.sha256()
        with image.open("rb") as f:
            for chunk in iter(lambda: f.read(65536), b""):
                digest.update(chunk)
        (staging / (name + ".sha256")).write_text(
            f"{digest.hexdigest()}  {name}\n", encoding="ascii")
        if mode == "release":
            ota_sign.sign(key, image, version)
            if not (staging / (name + ".manifest.signed")).is_file():
                raise ValueError("Signed manifest not produced")

        # An exclusive output reservation prevents a concurrent packaging run
        # from replacing an existing release. Clean up only our own outputs.
        created = []
        try:
            for asset in names:
                dest = output / asset
                with dest.open("xb") as placeholder:
                    created.append(dest)
                    # Keep placeholder empty until atomic rename below.
            for asset in names:
                os.replace(staging / asset, output / asset)
        except BaseException:
            for dest in created:
                dest.unlink(missing_ok=True)
            raise

    print(f"APP: {size} bytes + {ota_sign.SIZE-size} bytes of 0xff padding")
    for asset in names:
        print(output / asset)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("firmware", "release"))
    parser.add_argument("image", type=Path)
    args = parser.parse_args()
    try:
        package(args.mode, args.image, Path(__file__).resolve().parent)
    except (OSError, ValueError) as exc:
        parser.exit(1, f"FATAL: {exc}\n")


if __name__ == "__main__":
    main()
