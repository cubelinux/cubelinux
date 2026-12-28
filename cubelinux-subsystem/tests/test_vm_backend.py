from __future__ import annotations

import contextlib
import hashlib
import json
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

from cubelinux_subsystem import vm_backend


class VmBackendTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name)
        self.images = self.root / "image" / "usr/lib/cubelinux-subsystem/images"
        self.images.mkdir(parents=True)
        self.commit = "a" * 40
        self.guest = self.images / self.commit
        self.guest.mkdir()
        self.base = self.guest / "base.qcow2"
        self.base.write_bytes(b"fixture qcow2 contents")
        self.metadata = {
            "architecture": "amd64",
            "allocated_size_bytes": self.base.stat().st_size,
            "format": "qcow2",
            "image_digest": "sha256:" + "b" * 64,
            "image_path": f"{self.commit}/base.qcow2",
            "sha256": hashlib.sha256(self.base.read_bytes()).hexdigest(),
            "source_commit": self.commit,
            "virtual_size_bytes": 1024 * 1024 * 1024,
        }
        (self.guest / "metadata.json").write_text(json.dumps(self.metadata), encoding="utf-8")
        (self.images / "current.json").write_text(
            json.dumps({"metadata_path": f"{self.commit}/metadata.json", "source_commit": self.commit}),
            encoding="utf-8",
        )
        self.data_root = self.root / "user-data"
        self.firmware_code = self.root / "OVMF_CODE.fd"
        self.firmware_vars = self.root / "OVMF_VARS.fd"
        self.firmware_code.write_bytes(b"uefi code")
        self.firmware_vars.write_bytes(b"uefi variables")

    def tearDown(self) -> None:
        self.temporary.cleanup()

    def test_initialize_builds_private_instance_from_local_template(self) -> None:
        def fake_run(command: list[str], **_kwargs: object) -> SimpleNamespace:
            commands.append(command[0])
            if command[0] == "cloud-localds":
                Path(command[1]).write_bytes(b"NoCloud seed")
            elif command[0] == "qemu-img":
                Path(command[-1]).write_bytes(b"writable overlay")
            return SimpleNamespace(returncode=0, stderr="")

        commands: list[str] = []
        with (
            patch.object(vm_backend, "GUEST_IMAGES", self.images),
            patch.object(vm_backend, "_data_root", return_value=self.data_root),
            patch.object(vm_backend, "_ovmf_files", return_value=(self.firmware_code, self.firmware_vars)),
            patch("cubelinux_subsystem.vm_backend.platform.machine", return_value="x86_64"),
            patch.object(vm_backend.shutil, "which", side_effect=lambda name: name),
            patch.object(vm_backend.subprocess, "run", side_effect=fake_run),
        ):
            stale_setup = self.data_root / "instances" / ".default.setup-interrupted"
            stale_setup.mkdir(parents=True)
            (stale_setup / "partial-copy").write_bytes(b"partial")
            vm_backend.initialize()
            instance = vm_backend._instance_dir()
            self.assertTrue(vm_backend.is_initialized())
            self.assertEqual((instance / "base.qcow2").read_bytes(), self.base.read_bytes())
            self.assertTrue((instance / "seed.iso").is_file())
            self.assertTrue((instance / "system.qcow2").is_file())
            user_data = (instance / "user-data").read_text(encoding="utf-8")
            self.assertIn("serial-getty@ttyS0.service", user_data)
            self.assertIn("--autologin cubelinux", user_data)
            self.assertFalse((instance / "id_ed25519").exists())
            state = json.loads((instance / "instance.json").read_text(encoding="utf-8"))
            self.assertEqual(state["source_commit"], self.commit)
            self.assertFalse(stale_setup.exists())
            self.assertEqual(commands, ["cloud-localds", "qemu-img"])

    def test_initialize_rejects_a_guest_checksum_mismatch(self) -> None:
        self.metadata["sha256"] = "0" * 64
        (self.guest / "metadata.json").write_text(json.dumps(self.metadata), encoding="utf-8")
        with (
            patch.object(vm_backend, "GUEST_IMAGES", self.images),
            patch.object(vm_backend, "_data_root", return_value=self.data_root),
            patch.object(vm_backend.shutil, "which", side_effect=lambda name: name),
            patch.object(vm_backend, "_ovmf_files", return_value=(self.firmware_code, self.firmware_vars)),
        ):
            with self.assertRaisesRegex(vm_backend.SubsystemError, "SHA-256"):
                vm_backend.initialize()
            self.assertFalse(vm_backend._instance_dir().exists())

    def test_repeated_setup_does_not_replace_guest_changes(self) -> None:
        def fake_run(command: list[str], **_kwargs: object) -> SimpleNamespace:
            if command[0] == "cloud-localds":
                Path(command[1]).write_bytes(b"NoCloud seed")
            elif command[0] == "qemu-img":
                Path(command[-1]).write_bytes(b"initial guest data")
            return SimpleNamespace(returncode=0, stderr="")

        with (
            patch.object(vm_backend, "GUEST_IMAGES", self.images),
            patch.object(vm_backend, "_data_root", return_value=self.data_root),
            patch.object(vm_backend, "_ovmf_files", return_value=(self.firmware_code, self.firmware_vars)),
            patch("cubelinux_subsystem.vm_backend.platform.machine", return_value="x86_64"),
            patch.object(vm_backend.shutil, "which", side_effect=lambda name: name),
            patch.object(vm_backend.subprocess, "run", side_effect=fake_run),
        ):
            vm_backend.initialize()
            overlay = vm_backend._instance_dir() / "system.qcow2"
            overlay.write_bytes(b"changes made in Fedora")
            vm_backend.initialize()
            self.assertEqual(overlay.read_bytes(), b"changes made in Fedora")

    def test_reset_removes_only_the_default_vm_directory(self) -> None:
        with patch.object(vm_backend, "_data_root", return_value=self.data_root):
            instance = vm_backend._instance_dir()
        instance.mkdir(parents=True)
        (instance / "system.qcow2").write_bytes(b"guest data")
        sibling = instance.parent / "another-file"
        sibling.write_text("keep", encoding="utf-8")
        with (
            patch.object(vm_backend, "_data_root", return_value=self.data_root),
            patch.object(vm_backend, "_operation_lock", return_value=contextlib.nullcontext()),
            patch.object(vm_backend, "_stop_locked"),
            patch.object(vm_backend, "_create_instance_locked") as create_instance,
        ):
            vm_backend.reset()
        self.assertFalse(instance.exists())
        self.assertEqual(sibling.read_text(encoding="utf-8"), "keep")
        create_instance.assert_called_once_with(None)

    def test_start_uses_tcg_serial_console_without_inbound_forward_when_kvm_is_unavailable(self) -> None:
        instance = self.data_root / "instances" / "default"
        instance.mkdir(parents=True)
        (instance / "system.qcow2").write_bytes(b"overlay")
        (instance / "seed.iso").write_bytes(b"seed")
        (instance / "OVMF_VARS.fd").write_bytes(b"vars")
        (instance / "instance.json").write_text(
            json.dumps(
                {"architecture": "amd64", "firmware_code": str(self.firmware_code)}
            ),
            encoding="utf-8",
        )
        qmp = self.root / "runtime" / "cubelinux-subsystem.qmp"
        serial = self.root / "runtime" / "cubelinux-subsystem.serial"
        qmp.parent.mkdir()
        qemu_process = SimpleNamespace(returncode=0, stderr="")
        with (
            patch.object(vm_backend, "_data_root", return_value=self.data_root),
            patch.object(vm_backend, "_operation_lock", return_value=contextlib.nullcontext()),
            patch.object(vm_backend, "is_initialized", return_value=True),
            patch.object(vm_backend, "_qemu_pid", side_effect=(None, 4242, 4242)),
            patch.object(vm_backend, "_qmp_path", return_value=qmp),
            patch.object(vm_backend, "_serial_path", return_value=serial),
            patch.object(vm_backend, "_create_instance_locked"),
            patch("cubelinux_subsystem.vm_backend.platform.machine", return_value="x86_64"),
            patch(
                "cubelinux_subsystem.vm_backend.os.sysconf",
                side_effect=(4096, 2 * 1024 * 1024),
                create=True,
            ),
            patch("cubelinux_subsystem.vm_backend.os.open", side_effect=OSError("no KVM")),
            patch("cubelinux_subsystem.vm_backend.shutil.which", return_value="qemu-system-x86_64"),
            patch("cubelinux_subsystem.vm_backend.subprocess.run", return_value=qemu_process) as run,
        ):
            self.assertIsNone(vm_backend.start())

        command = run.call_args.args[0]
        self.assertEqual(command[command.index("-accel") + 1], "tcg,thread=multi")
        self.assertIn("user,id=net0", command)
        self.assertNotIn("hostfwd", " ".join(command))
        self.assertIn("-daemonize", command)
        self.assertIn(
            f"socket,id=serial0,path={serial},server=on,wait=off",
            command,
        )
        self.assertTrue(any(str(instance / "seed.iso") in argument for argument in command))

    def test_guest_metadata_cannot_escape_image_directory(self) -> None:
        pointer = {"metadata_path": "../outside.json", "source_commit": self.commit}
        (self.images / "current.json").write_text(json.dumps(pointer), encoding="utf-8")
        with patch.object(vm_backend, "GUEST_IMAGES", self.images):
            with self.assertRaisesRegex(vm_backend.SubsystemError, "pointer is invalid"):
                vm_backend._read_guest_metadata()

    def test_missing_bundled_guest_has_a_clear_error(self) -> None:
        with patch.object(vm_backend, "GUEST_IMAGES", self.root / "missing"):
            with self.assertRaisesRegex(vm_backend.SubsystemError, "guest image is missing"):
                vm_backend._read_guest_metadata()

    def test_status_reports_not_installed_stopped_and_running(self) -> None:
        with patch.object(vm_backend, "is_initialized", return_value=False):
            self.assertEqual(vm_backend.status(), "not-installed")
        with (
            patch.object(vm_backend, "is_initialized", return_value=True),
            patch.object(vm_backend, "_qemu_pid", return_value=None),
        ):
            self.assertEqual(vm_backend.status(), "stopped")
        with (
            patch.object(vm_backend, "is_initialized", return_value=True),
            patch.object(vm_backend, "_qemu_pid", return_value=1234),
        ):
            self.assertEqual(vm_backend.status(), "running")

    def test_stop_requests_guest_powerdown_before_removing_qemu(self) -> None:
        instance = self.data_root / "instances" / "default"
        instance.mkdir(parents=True)
        qmp = self.root / "runtime" / "subsystem.qmp"
        qmp.parent.mkdir()
        (instance / "instance.json").write_text(
            json.dumps({"qmp_socket": str(qmp)}), encoding="utf-8"
        )
        with (
            patch.object(vm_backend, "_data_root", return_value=self.data_root),
            patch.object(vm_backend, "_operation_lock", return_value=contextlib.nullcontext()),
            patch.object(vm_backend, "_qemu_pid", side_effect=(4242, None)),
            patch.object(vm_backend, "_qmp_command") as qmp_command,
            patch.object(Path, "is_socket", return_value=True),
            patch.object(vm_backend.time, "monotonic", side_effect=(0, 0)),
        ):
            vm_backend.stop()
        qmp_command.assert_called_once_with(qmp, "system_powerdown")


if __name__ == "__main__":
    unittest.main()
