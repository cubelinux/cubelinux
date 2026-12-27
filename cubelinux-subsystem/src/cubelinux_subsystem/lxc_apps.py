"""Translate host launcher requests into Fedora LXC app launches."""

from __future__ import annotations

import os
import pwd
import shlex
import subprocess
from pathlib import Path
from urllib.parse import unquote, urlparse

from .lxc_backend import (
    CONTAINER_NAME, CONTAINER_RUNTIME_DIR, GUEST_ID, SubsystemError,
    _account, _container_running, _container_runtime_value,
    _ensure_guest_host_runtime_path, _ensure_guest_x11_socket_path,
    _ensure_gpu_device_mounts,
    _ensure_host_desktop_mounts,
    _ensure_flathub_remote, _ensure_slirp_config, _ensure_slirp_network, _home,
    _host_runtime_dir, _lxc_path, _rootfs_path, _start_container,
    _stop_container, is_initialized,
)



def _host_argument_to_guest(value: str, account: pwd.struct_passwd) -> str:
    """Translate host file arguments under the shared home into Fedora paths."""
    parsed = urlparse(value)
    if parsed.scheme == "file":
        value = unquote(parsed.path)
    host_path = Path(value)
    try:
        relative = host_path.resolve(strict=False).relative_to(_home())
    except (OSError, ValueError):
        return value
    return str(Path("/home") / account.pw_name / relative)


def _desktop_exec_arguments(
    exec_value: str,
    values: list[str],
    name: str,
    desktop_file: str,
    icon: str,
    account: pwd.struct_passwd,
) -> list[str]:
    """Parse Desktop Entry Exec tokens and expand its standard field codes."""
    try:
        tokens = shlex.split(exec_value, posix=True)
    except ValueError as error:
        raise SubsystemError(f"The Fedora app has an invalid Exec entry: {error}") from error
    result: list[str] = []
    file_codes = {"f", "F", "u", "U"}
    for token in tokens:
        if token in ("%F", "%U"):
            result.extend(_host_argument_to_guest(value, account) for value in values)
            continue
        if token in ("%f", "%u"):
            if values:
                result.append(_host_argument_to_guest(values[0], account))
            continue
        if token == "%i":
            if icon:
                result.extend(("--icon", icon))
            continue
        output = ""
        index = 0
        while index < len(token):
            if token[index] != "%" or index + 1 >= len(token):
                output += token[index]
                index += 1
                continue
            code = token[index + 1]
            index += 2
            if code == "%":
                output += "%"
            elif code == "c":
                output += name
            elif code == "k":
                output += desktop_file
            elif code in file_codes:
                output += _host_argument_to_guest(values[0], account) if values else ""
            # Unknown/deprecated field codes are removed per the desktop-entry spec.
        if output:
            result.append(output)
    if not result:
        raise SubsystemError("The Fedora app's Exec entry did not contain a program.")
    return result



def launch_app(desktop_file: str, files: list[str] | None = None) -> int:
    """Launch a discovered Fedora desktop application from the host session."""
    if not is_initialized():
        raise SubsystemError("Linux Subsystem is not set up yet. Open it from the application menu first.")
    from .app_discovery import _display_name, _parse_desktop

    account = _account()
    relative = Path(desktop_file)
    if relative.is_absolute() or ".." in relative.parts:
        raise SubsystemError("Invalid Fedora desktop application identifier.")
    rootfs = _rootfs_path().resolve()
    user_prefix = f"home/{account.pw_name}/.local/share/flatpak/exports/share/applications/"
    if relative.as_posix().startswith(user_prefix):
        user_home = _home().resolve()
        user_suffix = relative.as_posix()[len(user_prefix):]
        source = (user_home / ".local/share/flatpak/exports/share/applications" / user_suffix).resolve()
        try:
            source.relative_to(user_home)
        except ValueError as error:
            raise SubsystemError("Invalid Fedora desktop application identifier.") from error
    else:
        source = (rootfs / relative).resolve()
        try:
            source.relative_to(rootfs)
        except ValueError as error:
            raise SubsystemError("Invalid Fedora desktop application identifier.") from error
    values = _parse_desktop(source)
    if values.get("Type") != "Application" or not values.get("Exec"):
        raise SubsystemError("The Fedora application entry is missing or cannot be launched.")
    network_config_changed = _ensure_slirp_config()
    gpu_mounts_changed = _ensure_gpu_device_mounts()
    mounts_changed = _ensure_host_desktop_mounts(account)
    container_running = _container_running(print)
    if (
        mounts_changed or network_config_changed or gpu_mounts_changed
    ) and container_running:
        _stop_container(print)
        container_running = False
    if not container_running:
        _start_container(print)
    else:
        _ensure_slirp_network(print)
    _ensure_guest_x11_socket_path()
    guest_desktop_file = "/" + relative.as_posix()
    command = [
        "lxc-attach", "--name", CONTAINER_NAME, "--lxcpath", str(_lxc_path()),
        "--clear-env", "--uid", str(GUEST_ID), "--gid", str(GUEST_ID),
        "--set-var", f"HOME=/home/{account.pw_name}",
        "--set-var", f"USER={account.pw_name}",
        "--set-var", f"LOGNAME={account.pw_name}",
        "--set-var", "PATH=/usr/local/bin:/usr/bin:/usr/local/sbin:/usr/sbin:/bin:/sbin",
        "--set-var", "XDG_DATA_DIRS=/usr/local/share:/usr/share",
    ]
    runtime_dir = _host_runtime_dir(account)
    if runtime_dir:
        command.extend(["--set-var", f"XDG_RUNTIME_DIR={CONTAINER_RUNTIME_DIR}"])
    for variable in (
        "DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "DBUS_SESSION_BUS_ADDRESS",
        "PULSE_SERVER", "PIPEWIRE_REMOTE", "XDG_SESSION_TYPE", "XDG_CURRENT_DESKTOP",
        "QT_QPA_PLATFORM", "LANG", "LC_ALL", "LC_CTYPE",
    ):
        value = os.environ.get(variable)
        if value:
            if runtime_dir:
                value = _container_runtime_value(value, runtime_dir)
            command.extend(["--set-var", f"{variable}={value}"])
    argv = _desktop_exec_arguments(
        values["Exec"], files or [], _display_name(values), guest_desktop_file,
        values.get("Icon", ""), account
    )
    if Path(argv[0]).name == "flatpak":
        _ensure_guest_host_runtime_path(account)
    app_command = Path(argv[0]).name
    if app_command == "plasma-discover" and container_running:
        _ensure_flathub_remote(print)
    # These services must activate on a runtime-local bus, not the forwarded
    # Plasma session bus from the host.
    if app_command in {"flatpak", "plasma-discover"}:
        argv = ["dbus-launch", "--exit-with-session", *argv]
    command.extend(["--", *argv])
    return subprocess.run(command, check=False).returncode
