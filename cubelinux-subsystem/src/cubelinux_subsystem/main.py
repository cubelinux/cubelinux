"""Launch and manage cubelinux Subsystem's local QEMU VM."""

import argparse
import json
import os
import platform
import subprocess
import sys
from pathlib import Path

import PySide6
from PySide6.QtCore import QUrl, __version__ as qt_build_version, qVersion
from PySide6.QtQuickControls2 import QQuickStyle
from PySide6.QtQml import QQmlApplicationEngine
from PySide6.QtWidgets import QApplication

from . import vm_backend
from .controller import SetupController
from .version import __version__


def _about_components_json() -> str:
    try:
        os_release = platform.freedesktop_os_release()
    except (AttributeError, OSError):
        os_release = {}

    def package_version(package: str) -> str:
        try:
            result = subprocess.run(
                ["rpm", "-q", "--qf", "%{VERSION}-%{RELEASE}", package],
                capture_output=True,
                check=True,
                text=True,
                timeout=2,
            )
        except (OSError, subprocess.SubprocessError):
            return ""
        return result.stdout.strip()

    components = [
        {
            "name": "PySide6",
            "description": "Qt for Python",
            "version": PySide6.__version__,
        },
        {
            "name": "Qt (build)",
            "description": "Qt version used by PySide6",
            "version": qt_build_version,
        },
        {"name": "Qt (runtime)", "description": "Qt libraries", "version": qVersion()},
        {
            "name": "KDE Frameworks (Kirigami)",
            "description": "Kirigami package",
            "version": package_version("kf6-kirigami"),
        },
        {
            "name": "QEMU",
            "description": "Local virtual machine monitor",
            "version": package_version("qemu-kvm-core"),
        },
        {
            "name": "Waypipe",
            "description": "Wayland guest-window forwarding",
            "version": package_version("waypipe"),
        },
        {
            "name": "Operating system",
            "description": os_release.get("PRETTY_NAME", os_release.get("NAME", "Linux")),
            "version": os_release.get("VERSION_ID", ""),
        },
        {"name": "Kernel", "description": "Linux kernel", "version": platform.release()},
        {"name": "Architecture", "description": "System architecture", "version": platform.machine()},
    ]
    return json.dumps([item for item in components if item["version"]], ensure_ascii=False)


def _run_command(arguments: list[str]) -> int:
    parser = argparse.ArgumentParser(prog="cubelinux-subsystem")
    parser.add_argument(
        "command",
        choices=("init", "start", "stop", "status", "open-terminal", "connect"),
    )
    parsed = parser.parse_args(arguments)
    try:
        if parsed.command == "init":
            vm_backend.initialize(print)
        elif parsed.command == "start":
            vm_backend.start(print)
        elif parsed.command == "stop":
            vm_backend.stop()
        elif parsed.command == "open-terminal":
            vm_backend.open_terminal()
        elif parsed.command == "connect":
            return vm_backend.connect()
        else:
            print(vm_backend.status())
        return 0
    except (vm_backend.SubsystemError, OSError, ValueError) as error:
        print(f"cubelinux-subsystem: {error}", file=sys.stderr)
        return 1


def main() -> int:
    if len(sys.argv) > 1:
        return _run_command(sys.argv[1:])

    if not os.environ.get("QT_QUICK_CONTROLS_STYLE"):
        QQuickStyle.setStyle("org.kde.desktop")

    app = QApplication(sys.argv)
    app.setApplicationName("cubelinux-subsystem")
    app.setOrganizationName("cubelinux")
    controller = SetupController()
    engine = QQmlApplicationEngine()
    engine.rootContext().setContextProperty("setupController", controller)
    engine.rootContext().setContextProperty("softwareVersion", __version__)
    engine.rootContext().setContextProperty("aboutComponentsJson", _about_components_json())
    qml_file = Path(__file__).parent / "qml" / "Main.qml"
    engine.load(QUrl.fromLocalFile(str(qml_file)))
    if not engine.rootObjects():
        return 1
    return app.exec()


if __name__ == "__main__":
    raise SystemExit(main())
