"""Manage the local QEMU guest used by cubelinux Subsystem."""

from __future__ import annotations

import contextlib
import hashlib
import json
import os
import platform
import secrets
import shutil
import signal
import socket
import subprocess
import sys
import time
import uuid
from pathlib import Path
from typing import Callable


class SubsystemError(RuntimeError):
    """A user-visible Subsystem VM operation failed."""


Progress = Callable[[str], None]
GUEST_IMAGES = Path("/usr/lib/cubelinux-subsystem/images")
INSTANCE_NAME = "default"
GUEST_USER = "cubelinux"
GUEST_AGENT_PORT = 4050
HOST_VSOCK_CID = 2
WAYPIPE_PORT_MIN = 20000
WAYPIPE_PORT_MAX = 60000
MAX_SHARED_FILE_BYTES = 2 * 1024**3


@contextlib.contextmanager
def _operation_lock():
    lock_dir = _instance_dir().parent
    lock_dir.mkdir(parents=True, exist_ok=True, mode=0o700)
    lock_path = lock_dir / ".operation.lock"
    descriptor = os.open(lock_path, os.O_CREAT | os.O_RDWR, 0o600)
    try:
        if os.name == "nt":
            import msvcrt

            if os.fstat(descriptor).st_size == 0:
                os.write(descriptor, b"\0")
            os.lseek(descriptor, 0, os.SEEK_SET)
            msvcrt.locking(descriptor, msvcrt.LK_LOCK, 1)
        else:
            import fcntl

            fcntl.flock(descriptor, fcntl.LOCK_EX)
        yield
    finally:
        if os.name == "nt":
            import msvcrt

            os.lseek(descriptor, 0, os.SEEK_SET)
            msvcrt.locking(descriptor, msvcrt.LK_UNLCK, 1)
        else:
            import fcntl

            fcntl.flock(descriptor, fcntl.LOCK_UN)
        os.close(descriptor)


def _data_root() -> Path:
    configured = os.environ.get("XDG_DATA_HOME")
    base = Path(configured).expanduser() if configured else Path.home() / ".local/share"
    return base / "cubelinux-subsystem"


def _instance_dir() -> Path:
    return _data_root() / "instances" / INSTANCE_NAME


def _read_guest_metadata() -> tuple[Path, dict[str, object]]:
    try:
        images_root = GUEST_IMAGES.resolve(strict=True)
        pointer = json.loads((images_root / "current.json").read_text(encoding="utf-8"))
    except FileNotFoundError as error:
        raise SubsystemError(
            "The bundled Fedora guest image is missing. Update or reinstall cubelinux to add it."
        ) from error
    except (OSError, json.JSONDecodeError) as error:
        raise SubsystemError("The bundled Fedora guest image metadata could not be read.") from error
    if not isinstance(pointer, dict):
        raise SubsystemError("The bundled Fedora guest image pointer is invalid.")
    source_commit = pointer.get("source_commit")
    metadata_value = pointer.get("metadata_path")
    if (
        not isinstance(source_commit, str)
        or len(source_commit) != 40
        or any(char not in "0123456789abcdef" for char in source_commit)
        or not isinstance(metadata_value, str)
    ):
        raise SubsystemError("The bundled Fedora guest image pointer is invalid.")
    metadata_relative = Path(metadata_value)
    if metadata_relative.is_absolute() or ".." in metadata_relative.parts:
        raise SubsystemError("The bundled Fedora guest image pointer is invalid.")
    try:
        metadata_path = (images_root / metadata_relative).resolve(strict=True)
    except OSError as error:
        raise SubsystemError("The bundled Fedora guest image metadata is missing.") from error
    if not metadata_path.is_relative_to(images_root):
        raise SubsystemError("The bundled Fedora guest image metadata is outside its image directory.")
    try:
        metadata = json.loads(metadata_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        raise SubsystemError("The bundled Fedora guest image metadata could not be read.") from error
    if not isinstance(metadata, dict) or not isinstance(metadata.get("image_path"), str):
        raise SubsystemError("The bundled Fedora guest image metadata is invalid.")
    image_relative = Path(metadata["image_path"])
    if image_relative.is_absolute() or ".." in image_relative.parts:
        raise SubsystemError("The bundled Fedora guest image path is invalid.")
    try:
        image_path = (images_root / image_relative).resolve(strict=True)
    except OSError as error:
        raise SubsystemError("The bundled Fedora guest disk is missing.") from error
    if not image_path.is_relative_to(images_root):
        raise SubsystemError("The bundled Fedora guest disk is outside its image directory.")
    if (
        metadata.get("format") != "qcow2"
        or metadata.get("architecture") != "amd64"
        or metadata.get("source_commit") != source_commit
        or not isinstance(metadata.get("sha256"), str)
        or len(metadata["sha256"]) != 64
        or any(char not in "0123456789abcdef" for char in metadata["sha256"])
        or not isinstance(metadata.get("allocated_size_bytes"), int)
        or metadata["allocated_size_bytes"] <= 0
        or not isinstance(metadata.get("virtual_size_bytes"), int)
        or metadata["virtual_size_bytes"] <= 0
    ):
        raise SubsystemError("The bundled Fedora guest image metadata is invalid.")
    if image_path.stat().st_size <= 0:
        raise SubsystemError("The bundled Fedora guest disk is empty.")
    return image_path, metadata


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def _write_json(path: Path, value: dict[str, object]) -> None:
    temporary = path.with_suffix(path.suffix + ".tmp")
    temporary.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    os.chmod(temporary, 0o600)
    os.replace(temporary, path)


def _copy_guest_image(source: Path, destination: Path, expected_sha256: str) -> None:
    digest = hashlib.sha256()
    with source.open("rb") as input_stream, destination.open("xb") as output_stream:
        for block in iter(lambda: input_stream.read(1024 * 1024), b""):
            digest.update(block)
            output_stream.write(block)
        output_stream.flush()
        os.fsync(output_stream.fileno())
    if digest.hexdigest() != expected_sha256:
        destination.unlink(missing_ok=True)
        raise SubsystemError("The bundled guest image failed its SHA-256 check.")
    os.chmod(destination, 0o444)


def _create_instance_locked(progress: Progress | None = None) -> None:
    report = progress or (lambda _message: None)
    if platform.machine().lower() not in {"x86_64", "amd64"}:
        raise SubsystemError("The bundled Subsystem guest currently requires an x86_64 host.")
    if not shutil.which("qemu-system-x86_64"):
        raise SubsystemError("QEMU for x86_64 is not installed on this system.")
    if not shutil.which("cloud-localds") or not shutil.which("qemu-img"):
        raise SubsystemError("The local VM setup tools are not installed on this system.")
    firmware_code, vars_template = _ovmf_files()
    source, metadata = _read_guest_metadata()
    instances = _instance_dir().parent
    instances.mkdir(parents=True, exist_ok=True, mode=0o700)
    os.chmod(instances, 0o700)
    for leftover in instances.glob(f".{INSTANCE_NAME}.setup-*"):
        if leftover.is_symlink():
            leftover.unlink(missing_ok=True)
        elif leftover.is_dir():
            shutil.rmtree(leftover, ignore_errors=True)
    destination = _instance_dir()
    if destination.exists():
        if is_initialized():
            return
        raise SubsystemError(
            f"VM setup left an incomplete directory at {destination}. "
            "Remove that directory before starting setup again."
        )

    required_bytes = int(metadata["allocated_size_bytes"]) + 512 * 1024 * 1024
    if shutil.disk_usage(instances).free < required_bytes:
        required_gib = required_bytes / (1024**3)
        raise SubsystemError(
            f"There is not enough free space for the bundled guest image. "
            f"Free about {required_gib:.1f} GiB and try again."
        )

    report("Preparing private VM storage")
    staging = instances / f".{INSTANCE_NAME}.setup-{uuid.uuid4().hex}"
    staging.mkdir(mode=0o700)
    try:
        base = staging / "base.qcow2"
        report("Copying the bundled Fedora guest image")
        _copy_guest_image(source, base, str(metadata["sha256"]))

        report("Preparing your local guest console")
        (staging / "meta-data").write_text(
            f"instance-id: cubelinux-subsystem-{metadata['source_commit']}\n"
            "local-hostname: cubelinux-subsystem\n",
            encoding="utf-8",
        )
        (staging / "user-data").write_text(
            "#cloud-config\n"
            "hostname: cubelinux-subsystem\n"
            "manage_etc_hosts: true\n"
            "disable_root: true\n"
            "users:\n"
            f"  - name: {GUEST_USER}\n"
            "    gecos: cubelinux Subsystem\n"
            "    groups: [wheel]\n"
            "    shell: /bin/bash\n"
            "    lock_passwd: true\n"
            "    sudo: ['ALL=(ALL) NOPASSWD:ALL']\n"
            "write_files:\n"
            "  - path: /etc/systemd/system/serial-getty@ttyS0.service.d/cubelinux-subsystem.conf\n"
            "    owner: root:root\n"
            "    permissions: '0644'\n"
            "    content: |\n"
            "      [Service]\n"
            "      ExecStart=\n"
            "      ExecStart=-/sbin/agetty --autologin cubelinux --noclear --keep-baud 115200,57600,38400,9600 %I xterm-256color\n"
            "runcmd:\n"
            "  - [systemctl, daemon-reload]\n"
            "  - [systemctl, enable, --now, serial-getty@ttyS0.service]\n",
            encoding="utf-8",
        )
        cloud_localds = shutil.which("cloud-localds")
        if not cloud_localds:
            raise SubsystemError("The cloud-localds utility is not installed.")
        seed_result = subprocess.run(
            [cloud_localds, str(staging / "seed.iso"), str(staging / "user-data"), str(staging / "meta-data")],
            capture_output=True,
            text=True,
            timeout=120,
        )
        if seed_result.returncode != 0:
            raise SubsystemError(seed_result.stderr.strip() or "Could not create the local VM setup disk.")

        qemu_img = shutil.which("qemu-img")
        if not qemu_img:
            raise SubsystemError("QEMU disk tools are not installed.")
        overlay_result = subprocess.run(
            [qemu_img, "create", "-f", "qcow2", "-F", "qcow2", "-b", str(base), str(staging / "system.qcow2")],
            capture_output=True,
            text=True,
            timeout=120,
        )
        if overlay_result.returncode != 0:
            raise SubsystemError(overlay_result.stderr.strip() or "Could not create writable VM storage.")

        shutil.copyfile(vars_template, staging / "OVMF_VARS.fd")
        os.chmod(staging / "OVMF_VARS.fd", 0o600)
        _write_json(
            staging / "instance.json",
            {
                "architecture": "amd64",
                "guest_user": GUEST_USER,
                "source_commit": metadata["source_commit"],
                "firmware_code": str(firmware_code),
                "vsock_cid": secrets.randbelow(0x7FFFFFFD) + 3,
                "waypipe_port": secrets.randbelow(WAYPIPE_PORT_MAX - WAYPIPE_PORT_MIN + 1) + WAYPIPE_PORT_MIN,
                "created_at": int(time.time()),
            },
        )
        os.replace(staging, destination)
    except BaseException:
        shutil.rmtree(staging, ignore_errors=True)
        raise


def _ovmf_files() -> tuple[Path, Path]:
    pairs = (
        (Path("/usr/share/edk2/ovmf/OVMF_CODE.fd"), Path("/usr/share/edk2/ovmf/OVMF_VARS.fd")),
        (Path("/usr/share/OVMF/OVMF_CODE.fd"), Path("/usr/share/OVMF/OVMF_VARS.fd")),
    )
    for code, variables in pairs:
        if code.is_file() and variables.is_file():
            return code, variables
    raise SubsystemError("The Fedora UEFI virtual machine firmware is not installed.")


def is_initialized() -> bool:
    instance = _instance_dir()
    required = (
        "base.qcow2",
        "system.qcow2",
        "seed.iso",
        "meta-data",
        "user-data",
        "OVMF_VARS.fd",
        "instance.json",
    )
    if not all((instance / name).is_file() for name in required):
        return False
    try:
        state = json.loads((instance / "instance.json").read_text(encoding="utf-8"))
        firmware_code = Path(state["firmware_code"])
        return firmware_code.is_file() and state.get("architecture") == "amd64"
    except (KeyError, OSError, json.JSONDecodeError, TypeError):
        return False


def initialize(progress: Progress | None = None) -> None:
    """Create the user's writable VM and its local first-boot seed."""
    with _operation_lock():
        _create_instance_locked(progress)


def _qemu_pid() -> int | None:
    pid_path = _instance_dir() / "qemu.pid"
    try:
        pid = int(pid_path.read_text(encoding="ascii").strip())
        os.kill(pid, 0)
    except (OSError, ValueError):
        pid_path.unlink(missing_ok=True)
        return None
    command_path = Path(f"/proc/{pid}/cmdline")
    try:
        command = command_path.read_bytes()
    except OSError:
        pid_path.unlink(missing_ok=True)
        return None
    if str(_instance_dir() / "system.qcow2").encode() not in command:
        pid_path.unlink(missing_ok=True)
        return None
    return pid


def status() -> str:
    if not is_initialized():
        return "not-installed"
    return "running" if _qemu_pid() is not None else "stopped"


def acceleration() -> str:
    if not is_initialized():
        return ""
    try:
        state = json.loads((_instance_dir() / "instance.json").read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return ""
    return str(state.get("accelerator", ""))


def gpu_mode() -> str:
    if not is_initialized():
        return ""
    try:
        state = json.loads((_instance_dir() / "instance.json").read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return ""
    return str(state.get("gpu_mode", "2d"))


def _runtime_socket_path(name: str) -> Path:
    runtime = Path(os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}"))
    runtime.mkdir(parents=True, exist_ok=True, mode=0o700)
    path = runtime / f"cubelinux-subsystem.{name}"
    if len(os.fsencode(path)) >= 100:
        raise SubsystemError("The user runtime directory path is too long for QEMU.")
    path.unlink(missing_ok=True)
    return path


def _qmp_path() -> Path:
    return _runtime_socket_path("qmp")


def _serial_path() -> Path:
    return _runtime_socket_path("serial")


def _waypipe_pid(state: dict[str, object]) -> int | None:
    try:
        pid = int(state.get("waypipe_pid", 0))
        os.kill(pid, 0)
        command = Path(f"/proc/{pid}/cmdline").read_bytes()
        port = str(state.get("waypipe_port", "")).encode("ascii")
    except (OSError, ValueError, TypeError):
        return None
    if b"waypipe" not in command or port not in command:
        return None
    return pid


def _ensure_waypipe_client(state: dict[str, object]) -> bool:
    if state.get("vsock_enabled") is not True:
        raise SubsystemError("Host VSOCK access is unavailable. Guest app windows and file sharing need /dev/vhost-vsock access.")
    if not os.environ.get("WAYLAND_DISPLAY") or not os.environ.get("XDG_RUNTIME_DIR"):
        return False
    if _waypipe_pid(state) is not None:
        return True
    waypipe = shutil.which("waypipe")
    if not waypipe:
        raise SubsystemError("Waypipe is not installed. Update cubelinux to enable guest app windows.")
    port = int(state["waypipe_port"])
    log_path = Path(os.environ["XDG_RUNTIME_DIR"]) / "cubelinux-subsystem-waypipe.log"
    try:
        with log_path.open("ab") as log:
            process = subprocess.Popen(
                [waypipe, "--vsock", "--socket", f"{HOST_VSOCK_CID}:{port}", "client"],
                stdin=subprocess.DEVNULL,
                stdout=log,
                stderr=log,
                start_new_session=True,
            )
    except OSError as error:
        raise SubsystemError(f"Could not start Waypipe: {error}") from error
    time.sleep(0.2)
    if process.poll() is not None:
        try:
            detail = log_path.read_text(encoding="utf-8", errors="replace")[-1200:].strip()
        except OSError:
            detail = ""
        raise SubsystemError(detail or "Waypipe could not connect to the host Wayland session.")
    state["waypipe_pid"] = process.pid
    state.pop("waypipe_error", None)
    _write_json(_instance_dir() / "instance.json", state)
    return True


def _stop_waypipe_client(state: dict[str, object]) -> None:
    pid = _waypipe_pid(state)
    if pid is not None:
        try:
            os.kill(pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
    state.pop("waypipe_pid", None)


def _request_guest(
    request: dict[str, object],
    file_path: Path | None = None,
    timeout: float = 90,
) -> dict[str, object]:
    if not hasattr(socket, "AF_VSOCK"):
        raise SubsystemError("The host kernel does not provide VSOCK support.")
    instance = _instance_dir()
    state = json.loads((instance / "instance.json").read_text(encoding="utf-8"))
    if state.get("vsock_enabled") is not True:
        raise SubsystemError("This VM was started without VSOCK. Stop and start it again to enable guest apps and file sharing.")
    guest_cid = state.get("vsock_cid")
    if not isinstance(guest_cid, int) or guest_cid < 3:
        raise SubsystemError("The VM's private VSOCK address is invalid. Recreate the VM to repair it.")
    deadline = time.monotonic() + timeout
    last_error: OSError | None = None
    connection: socket.socket | None = None
    while time.monotonic() < deadline:
        candidate = socket.socket(socket.AF_VSOCK, socket.SOCK_STREAM)
        candidate.settimeout(5)
        try:
            candidate.connect((guest_cid, GUEST_AGENT_PORT))
            connection = candidate
            break
        except OSError as error:
            candidate.close()
            last_error = error
            if _qemu_pid() is None:
                break
            time.sleep(0.25)
    if connection is None:
        detail = f" ({last_error})" if last_error else ""
        raise SubsystemError(f"The Subsystem guest service is unavailable{detail}.")
    try:
        if file_path is not None:
            size = file_path.stat().st_size
            if size > MAX_SHARED_FILE_BYTES:
                raise SubsystemError("A shared file cannot be larger than 2 GiB.")
            request = {**request, "name": file_path.name, "size": size}
        connection.settimeout(120)
        connection.sendall(json.dumps(request, ensure_ascii=False).encode("utf-8") + b"\n")
        if file_path is not None:
            with file_path.open("rb") as source:
                for block in iter(lambda: source.read(1024 * 1024), b""):
                    connection.sendall(block)
        response_line = bytearray()
        while len(response_line) <= 64 * 1024:
            part = connection.recv(1)
            if not part or part == b"\n":
                break
            response_line.extend(part)
        response = json.loads(response_line.decode("utf-8"))
    except (OSError, json.JSONDecodeError, UnicodeDecodeError) as error:
        raise SubsystemError(f"Could not communicate with the Subsystem guest: {error}") from error
    finally:
        connection.close()
    if not isinstance(response, dict) or not response.get("ok"):
        message = response.get("error", "The guest rejected the request.") if isinstance(response, dict) else "The guest returned an invalid response."
        raise SubsystemError(str(message))
    return response


def list_apps() -> list[dict[str, str]]:
    """Return installed guest desktop entries for the host Subsystem UI."""
    with _operation_lock():
        _start_locked()
        state = json.loads((_instance_dir() / "instance.json").read_text(encoding="utf-8"))
        if not _ensure_waypipe_client(state):
            raise SubsystemError("Start Subsystem from a Wayland desktop session to show guest apps.")
        response = _request_guest({"command": "list-apps"})
        apps = response.get("apps")
        if not isinstance(apps, list):
            raise SubsystemError("The guest returned an invalid application list.")
        return [app for app in apps if isinstance(app, dict) and isinstance(app.get("id"), str) and isinstance(app.get("name"), str)]


def launch_app(app_id: str) -> str:
    """Launch one installed guest desktop entry through Waypipe."""
    with _operation_lock():
        _start_locked()
        state = json.loads((_instance_dir() / "instance.json").read_text(encoding="utf-8"))
        if not _ensure_waypipe_client(state):
            raise SubsystemError("Start Subsystem from a Wayland desktop session to open guest apps.")
        response = _request_guest(
            {"command": "launch-app", "app_id": app_id, "waypipe_port": state["waypipe_port"]}
        )
        return str(response.get("message", "Guest app launched."))


def share_files(paths: list[str]) -> str:
    """Copy host files into the guest's private Downloads share directory."""
    with _operation_lock():
        _start_locked()
        shared: list[str] = []
        for raw_path in paths:
            path = Path(raw_path).expanduser().resolve(strict=True)
            if not path.is_file():
                raise SubsystemError(f"Only regular files can be shared: {path.name}")
            _request_guest({"command": "receive-file"}, file_path=path)
            shared.append(path.name)
        if not shared:
            raise SubsystemError("Choose at least one file to share.")
        return f"Copied {len(shared)} file(s) to the guest's Downloads folder: {', '.join(shared)}"


def _start_locked(progress: Progress | None = None) -> None:
    if not is_initialized():
        _create_instance_locked(progress)
    if status() == "running":
        state_path = _instance_dir() / "instance.json"
        state = json.loads(state_path.read_text(encoding="utf-8"))
        if state.get("vsock_enabled") is not True:
            return
        try:
            waypipe_ready = _ensure_waypipe_client(state)
        except SubsystemError as error:
            state["waypipe_error"] = str(error)
            _write_json(state_path, state)
        else:
            if waypipe_ready:
                _write_json(state_path, state)
        return

    if platform.machine().lower() not in {"x86_64", "amd64"}:
        raise SubsystemError("The bundled Subsystem guest currently requires an x86_64 host.")
    try:
        total_memory = os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES")
    except (AttributeError, OSError, ValueError):
        total_memory = 0
    if total_memory and total_memory < 5 * 1024**3:
        raise SubsystemError("The Subsystem VM needs at least 5 GiB of host RAM; it is configured to use 4 GiB.")

    qemu = shutil.which("qemu-system-x86_64")
    if not qemu:
        raise SubsystemError("QEMU for x86_64 is not installed.")
    instance = _instance_dir()
    state_path = instance / "instance.json"
    state = json.loads(state_path.read_text(encoding="utf-8"))
    if not isinstance(state.get("vsock_cid"), int) or not isinstance(state.get("waypipe_port"), int):
        state["vsock_cid"] = secrets.randbelow(0x7FFFFFFD) + 3
        state["waypipe_port"] = secrets.randbelow(WAYPIPE_PORT_MAX - WAYPIPE_PORT_MIN + 1) + WAYPIPE_PORT_MIN
    qmp = _qmp_path()
    serial = _serial_path()
    try:
        kvm_fd = os.open("/dev/kvm", os.O_RDWR | getattr(os, "O_CLOEXEC", 0))
    except OSError:
        accelerator = "tcg,thread=multi"
        cpu = "max"
    else:
        os.close(kvm_fd)
        accelerator = "kvm"
        cpu = "host"
    state.update({
        "accelerator": accelerator,
        "qmp_socket": str(qmp),
        "serial_socket": str(serial),
        "waypipe_pid": None,
    })
    render_nodes = sorted(Path("/dev/dri").glob("renderD*")) if Path("/dev/dri").is_dir() else []
    render_node = next((path for path in render_nodes if os.access(path, os.R_OK | os.W_OK)), None)
    state["gpu_mode"] = "virgl" if render_node is not None else "2d"
    vsock_device = Path("/dev/vhost-vsock")
    vsock_enabled = vsock_device.exists() and os.access(vsock_device, os.R_OK | os.W_OK)
    state["vsock_enabled"] = vsock_enabled
    _write_json(state_path, state)
    base_command = [
        qemu, "-name", "cubelinux-subsystem", "-machine", "q35",
        "-accel", accelerator, "-cpu", cpu, "-smp", "2", "-m", "4096",
        "-nodefaults", "-no-user-config",
        "-chardev", f"socket,id=serial0,path={serial},server=on,wait=off",
        "-serial", "chardev:serial0", "-monitor", "none",
        "-drive", f"if=pflash,format=raw,readonly=on,file={state['firmware_code']}",
        "-drive", f"if=pflash,format=raw,file={instance / 'OVMF_VARS.fd'}",
        "-drive", f"if=none,id=system,format=qcow2,file={instance / 'system.qcow2'}",
        "-device", "virtio-blk-pci,drive=system,bootindex=1",
        "-drive", f"if=none,id=seed,readonly=on,format=raw,file={instance / 'seed.iso'}",
        "-device", "virtio-blk-pci,drive=seed",
        "-netdev", "user,id=net0", "-device", "virtio-net-pci,netdev=net0",
        "-qmp", f"unix:{qmp},server=on,wait=off",
        "-pidfile", str(instance / "qemu.pid"), "-daemonize",
    ]
    if vsock_enabled:
        base_command.extend(("-device", f"vhost-vsock-pci,guest-cid={state['vsock_cid']}"))
    graphics_modes = [("virgl", ["-display", f"egl-headless,rendernode={render_node}", "-device", "virtio-gpu-gl-pci"])] if render_node else []
    graphics_modes.append(("2d", ["-display", "none", "-device", "virtio-gpu-pci"]))
    result = None
    for mode, graphics_args in graphics_modes:
        try:
            result = subprocess.run(base_command[:-3] + graphics_args + base_command[-3:], capture_output=True, text=True, timeout=30)
        except (OSError, subprocess.TimeoutExpired) as error:
            raise SubsystemError(f"Could not start the local VM: {error}") from error
        if result.returncode == 0:
            time.sleep(0.2)
            if _qemu_pid() is not None:
                state["gpu_mode"] = mode
                break
            result = subprocess.CompletedProcess(result.args, 1, result.stdout, "QEMU exited during startup.")
        (instance / "qemu.pid").unlink(missing_ok=True)
    if result.returncode != 0:
        raise SubsystemError(result.stderr.strip() or "QEMU could not start the local VM.")
    if _qemu_pid() is None:
        raise SubsystemError("QEMU exited before the VM became ready. Check the VM startup details and try again.")
    _write_json(state_path, state)
    try:
        _ensure_waypipe_client(state)
    except SubsystemError as error:
        state["waypipe_error"] = str(error)
        _write_json(state_path, state)


def start(progress: Progress | None = None) -> None:
    with _operation_lock():
        _start_locked(progress)


def _qmp_command(path: Path, command: str) -> None:
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
        client.settimeout(5)
        client.connect(str(path))
        stream = client.makefile("rwb", buffering=0)
        stream.readline()  # QMP greeting
        stream.write(b'{"execute":"qmp_capabilities"}\r\n')
        stream.readline()
        stream.write(json.dumps({"execute": command}).encode("ascii") + b"\r\n")
        stream.readline()


def _stop_locked() -> None:
    pid = _qemu_pid()
    state_path = _instance_dir() / "instance.json"
    try:
        state = json.loads(state_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        state = {}
    _stop_waypipe_client(state)
    if state_path.is_file():
        _write_json(state_path, state)
    if pid is None:
        return
    qmp = Path(str(state.get("qmp_socket", "")))
    try:
        if qmp.is_socket():
            _qmp_command(qmp, "system_powerdown")
            deadline = time.monotonic() + 45
            while time.monotonic() < deadline:
                if _qemu_pid() is None:
                    qmp.unlink(missing_ok=True)
                    return
                time.sleep(0.5)
    except OSError:
        pass
    try:
        os.kill(pid, signal.SIGTERM)
    except ProcessLookupError:
        pass
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline and _qemu_pid() is not None:
        time.sleep(0.2)
    if _qemu_pid() is not None:
        os.kill(pid, signal.SIGKILL)
    qmp.unlink(missing_ok=True)


def stop() -> None:
    with _operation_lock():
        _stop_locked()


def reset(progress: Progress | None = None) -> None:
    """Delete only this user's VM, then create it from the installed guest base."""
    with _operation_lock():
        _stop_locked()
        shutil.rmtree(_instance_dir(), ignore_errors=False)
        _create_instance_locked(progress)


def _connect_serial(path: Path, timeout: float = 30) -> socket.socket:
    deadline = time.monotonic() + timeout
    last_error: OSError | None = None
    while time.monotonic() < deadline:
        client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            client.connect(str(path))
            return client
        except OSError as error:
            client.close()
            last_error = error
            if _qemu_pid() is None:
                break
            time.sleep(0.25)
    detail = f" ({last_error})" if last_error else ""
    raise SubsystemError(f"The guest serial console is unavailable{detail}.")


def _run_serial_console(path: Path) -> int:
    if not sys.stdin.isatty() or not sys.stdout.isatty():
        raise SubsystemError("The guest serial console needs an interactive terminal.")
    import select
    import termios
    import tty

    stdin_fd = sys.stdin.fileno()
    stdout_fd = sys.stdout.fileno()
    saved_terminal = termios.tcgetattr(stdin_fd)
    client = _connect_serial(path)
    try:
        tty.setraw(stdin_fd, termios.TCSANOW)
        while True:
            readable, _, _ = select.select([client, stdin_fd], [], [])
            if stdin_fd in readable:
                data = os.read(stdin_fd, 4096)
                if not data:
                    break
                client.sendall(data)
            if client in readable:
                data = client.recv(4096)
                if not data:
                    break
                os.write(stdout_fd, data)
    finally:
        termios.tcsetattr(stdin_fd, termios.TCSANOW, saved_terminal)
        client.close()
    return 0


def open_terminal() -> None:
    if not is_initialized():
        raise SubsystemError("The Subsystem VM has not been set up yet.")
    if status() != "running":
        start()
    konsole = shutil.which("konsole")
    executable = shutil.which("cubelinux-subsystem")
    if not konsole or not executable:
        raise SubsystemError("Konsole is not installed on this system.")
    try:
        subprocess.Popen(
            [konsole, "--separate", "--title", "cubelinux Subsystem", "-e", executable, "connect"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            start_new_session=True,
        )
    except OSError as error:
        raise SubsystemError(f"Could not open Konsole: {error}") from error


def connect() -> int:
    if not is_initialized() or status() != "running":
        raise SubsystemError("Start the Subsystem VM before opening a terminal.")
    instance = _instance_dir()
    state = json.loads((instance / "instance.json").read_text(encoding="utf-8"))
    serial_socket = state.get("serial_socket")
    if not isinstance(serial_socket, str):
        raise SubsystemError("The VM serial console has not been configured. Recreate the VM to repair it.")
    return _run_serial_console(Path(serial_socket))
