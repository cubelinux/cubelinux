#!/usr/bin/env python3
"""Validate metadata and stage the immutable Subsystem guest disk in the image."""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import shutil
import sys
from pathlib import Path


IMAGE_REF_RE = re.compile(
    r"ghcr\.io/cubelinux/cubelinux-subsystem-runtime:[A-Za-z0-9_][A-Za-z0-9_.-]{0,127}\Z"
)
COMMIT_RE = re.compile(r"[0-9a-f]{40}\Z")
DIGEST_RE = re.compile(r"sha256:[0-9a-f]{64}\Z")


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def stage(
    *,
    qcow2: Path,
    qemu_info_path: Path,
    rootfs: Path,
    image_ref: str,
    image_digest: str,
    source_commit: str,
    architecture: str,
    package_versions_path: Path,
) -> Path:
    if not IMAGE_REF_RE.fullmatch(image_ref):
        raise ValueError("guest image reference must use a cubelinux runtime tag")
    if not DIGEST_RE.fullmatch(image_digest):
        raise ValueError("pulled guest image digest is invalid")
    if not COMMIT_RE.fullmatch(source_commit):
        raise ValueError("guest source commit must be a full lowercase Git commit")
    if architecture != "amd64":
        raise ValueError("only amd64 guest disks are supported")
    package_versions: dict[str, str] = {}
    for line in package_versions_path.read_text(encoding="utf-8").splitlines():
        if not line:
            continue
        name, separator, version = line.partition("=")
        if not separator or not name or not version or name in package_versions:
            raise ValueError("guest package version report is invalid")
        package_versions[name] = version
    required_packages = {"cloud-init", "systemd"}
    if not required_packages.issubset(package_versions):
        raise ValueError("guest package version report is missing required packages")
    if not qcow2.is_file() or qcow2.stat().st_size == 0:
        raise ValueError("guest QCOW2 is missing or empty")

    qemu_info = json.loads(qemu_info_path.read_text(encoding="utf-8"))
    if qemu_info.get("format") != "qcow2":
        raise ValueError("image-builder output is not QCOW2")
    virtual_size = qemu_info.get("virtual-size")
    allocated_size = qemu_info.get("actual-size", qcow2.stat().st_size)
    if not isinstance(virtual_size, int) or virtual_size <= 0:
        raise ValueError("qemu-img did not report a valid virtual disk size")
    if not isinstance(allocated_size, int) or allocated_size <= 0:
        raise ValueError("qemu-img did not report a valid allocated disk size")

    images_root = rootfs / "usr/lib/cubelinux-subsystem/images"
    version_dir = images_root / source_commit
    if version_dir.exists():
        raise ValueError(f"guest image staging path already exists: {version_dir}")
    version_dir.mkdir(parents=True)
    target = version_dir / "base.qcow2"
    shutil.move(str(qcow2), str(target))
    target.chmod(0o444)

    metadata = {
        "architecture": architecture,
        "allocated_size_bytes": allocated_size,
        "format": "qcow2",
        "image_ref": image_ref,
        "image_digest": image_digest,
        "image_path": f"{source_commit}/base.qcow2",
        "package_versions": package_versions,
        "sha256": sha256_file(target),
        "source_commit": source_commit,
        "virtual_size_bytes": virtual_size,
    }
    (version_dir / "metadata.json").write_text(
        json.dumps(metadata, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    (images_root / "current.json").write_text(
        json.dumps(
            {"metadata_path": f"{source_commit}/metadata.json", "source_commit": source_commit},
            indent=2,
            sort_keys=True,
        )
        + "\n",
        encoding="utf-8",
    )
    return target


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qcow2", type=Path, required=True)
    parser.add_argument("--qemu-info", type=Path, required=True)
    parser.add_argument("--rootfs", type=Path, required=True)
    parser.add_argument("--image-ref", required=True)
    parser.add_argument("--image-digest", required=True)
    parser.add_argument("--source-commit", required=True)
    parser.add_argument("--architecture", required=True)
    parser.add_argument("--package-versions", type=Path, required=True)
    arguments = parser.parse_args()
    target = stage(
        qcow2=arguments.qcow2,
        qemu_info_path=arguments.qemu_info,
        rootfs=arguments.rootfs,
        image_ref=arguments.image_ref,
        image_digest=arguments.image_digest,
        source_commit=arguments.source_commit,
        architecture=arguments.architecture,
        package_versions_path=arguments.package_versions,
    )
    print(f"Staged Subsystem guest QCOW2 at {target}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, json.JSONDecodeError, ValueError) as error:
        print(f"Subsystem guest disk staging failed: {error}", file=sys.stderr)
        raise SystemExit(1)
