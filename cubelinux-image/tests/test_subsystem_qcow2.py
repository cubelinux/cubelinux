import json
import os
import sys
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

import prepare_image  # noqa: E402
import stage_subsystem_qcow2  # noqa: E402
import verify_image  # noqa: E402


IMAGE_REF = "ghcr.io/cubelinux/cubelinux-subsystem-runtime:feat-subsystem-bootc-qcow2"
IMAGE_DIGEST = "sha256:858b64e14b96589fdda6916308091c70c032716cd7db2a66726b414d9bf5a309"
SOURCE_COMMIT = "9b59eece82ae5d95d551c7b464e1c32e125995c1"


class SubsystemRuntimeConfigTests(unittest.TestCase):
    def test_accepts_runtime_tag(self):
        config = {
            "image_ref": IMAGE_REF,
            "architecture": "amd64",
        }

        self.assertEqual(prepare_image.validate_subsystem_runtime(config), config)

    def test_rejects_digest_reference(self):
        config = {
            "image_ref": f"ghcr.io/cubelinux/cubelinux-subsystem-runtime@{IMAGE_DIGEST}",
            "architecture": "amd64",
        }

        with self.assertRaisesRegex(ValueError, "must use a tag"):
            prepare_image.validate_subsystem_runtime(config)


class StageSubsystemQcow2Tests(unittest.TestCase):
    def _stage(self, root: Path) -> Path:
        qcow2 = root / "guest.qcow2"
        qcow2.write_bytes(b"test qcow image bytes")
        qemu_info = root / "qemu-info.json"
        qemu_info.write_text(
            json.dumps(
                {
                    "format": "qcow2",
                    "virtual-size": 8 * 1024**3,
                    "actual-size": qcow2.stat().st_size,
                }
            ),
            encoding="utf-8",
        )
        package_versions = root / "package-versions.txt"
        package_versions.write_text(
            "cloud-init=24.4-1.fc44.noarch\nsystemd=257-1.fc44.x86_64\n",
            encoding="utf-8",
        )
        return stage_subsystem_qcow2.stage(
            qcow2=qcow2,
            qemu_info_path=qemu_info,
            rootfs=root / "rootfs",
            image_ref=IMAGE_REF,
            image_digest=IMAGE_DIGEST,
            source_commit=SOURCE_COMMIT,
            architecture="amd64",
            package_versions_path=package_versions,
        )

    def test_stages_read_only_disk_and_metadata_pointer(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            target = self._stage(root)

            self.assertEqual(
                target,
                root / "rootfs/usr/lib/cubelinux-subsystem/images" / SOURCE_COMMIT / "base.qcow2",
            )
            self.assertEqual(target.read_bytes(), b"test qcow image bytes")
            current = json.loads(
                (root / "rootfs/usr/lib/cubelinux-subsystem/images/current.json").read_text(
                    encoding="utf-8"
                )
            )
            self.assertEqual(current["source_commit"], SOURCE_COMMIT)
            metadata = json.loads((target.parent / "metadata.json").read_text(encoding="utf-8"))
            self.assertEqual(
                metadata["package_versions"]["cloud-init"],
                "24.4-1.fc44.noarch",
            )
            verify_image.verify_subsystem_guest_image(root / "rootfs")
            if os.name != "nt":
                self.assertEqual(target.stat().st_mode & 0o222, 0)

    def test_rejects_guest_disk_with_changed_contents(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            target = self._stage(root)
            target.chmod(0o644)
            target.write_bytes(b"changed")

            with self.assertRaisesRegex(ValueError, "does not match its checksum"):
                verify_image.verify_subsystem_guest_image(root / "rootfs")

    def test_rejects_wrong_guest_architecture(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            qcow2 = root / "guest.qcow2"
            qcow2.write_bytes(b"test qcow image bytes")
            info = root / "qemu-info.json"
            info.write_text(
                json.dumps({"format": "qcow2", "virtual-size": 1024}),
                encoding="utf-8",
            )
            package_versions = root / "package-versions.txt"
            package_versions.write_text(
                "cloud-init=24.4-1.fc44.noarch\nsystemd=257-1.fc44.x86_64\n",
                encoding="utf-8",
            )

            with self.assertRaisesRegex(ValueError, "only amd64"):
                stage_subsystem_qcow2.stage(
                    qcow2=qcow2,
                    qemu_info_path=info,
                    rootfs=root / "rootfs",
                    image_ref=IMAGE_REF,
                    image_digest=IMAGE_DIGEST,
                    source_commit=SOURCE_COMMIT,
                    architecture="arm64",
                    package_versions_path=package_versions,
                )


if __name__ == "__main__":
    unittest.main()
