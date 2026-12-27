"""Discover Fedora desktop applications and publish launchers to the host."""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import time
from pathlib import Path

from .lxc_backend import _account, _home, _rootfs_path
from .port_forwarding import PortForwardingMonitor


_MARKER = "X-CubeLinux-Subsystem-HostLauncher=true"
_EXTENSIONS = (".svg", ".png", ".xpm")


def _applications_dir() -> Path:
    return Path(os.environ.get("XDG_DATA_HOME", Path.home() / ".local/share")) / "applications"


def _parse_desktop(path: Path) -> dict[str, str]:
    values: dict[str, str] = {}
    in_entry = False
    try:
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return values
    for line in lines:
        line = line.strip()
        if line.startswith("[") and line.endswith("]"):
            in_entry = line == "[Desktop Entry]"
            continue
        if in_entry and "=" in line and not line.startswith("#"):
            key, value = line.split("=", 1)
            values[key] = value
    return values


def _display_name(values: dict[str, str]) -> str:
    language = os.environ.get("LANG", "").split(".", 1)[0].split("@", 1)[0]
    candidates = [f"Name[{language}]", f"Name[{language.split('_', 1)[0]}]", "Name"]
    return next((values[key] for key in candidates if values.get(key)), "")


def _app_sources(rootfs: Path) -> list[Path]:
    directories = (
        rootfs / "usr/share/applications",
        rootfs / "usr/local/share/applications",
        rootfs / "var/lib/flatpak/exports/share/applications",
        _home() / ".local/share/flatpak/exports/share/applications",
    )
    found: list[Path] = []
    seen: set[Path] = set()
    for directory in directories:
        if directory.is_dir():
            for source in sorted(directory.rglob("*.desktop")):
                if source not in seen:
                    found.append(source)
                    seen.add(source)
    return found


def _guest_desktop_path(rootfs: Path, source: Path) -> str | None:
    try:
        relative = source.relative_to(rootfs)
    except ValueError:
        account = _account()
        home = _home()
        try:
            relative = source.relative_to(home)
            allowed_root = home.resolve(strict=True)
        except (OSError, ValueError):
            return None
        guest_prefix = Path("home") / account.pw_name
    else:
        try:
            allowed_root = rootfs.resolve(strict=True)
        except OSError:
            return None
        guest_prefix = Path()

    try:
        # Preserve exported Flatpak paths instead of replacing them with the
        # symlink target inside the deployment. Still reject broken symlinks
        # and targets that leave the rootfs or shared home.
        source.resolve(strict=True).relative_to(allowed_root)
    except (OSError, ValueError):
        return None
    return (guest_prefix / relative).as_posix()


def _icon_source(rootfs: Path, icon: str) -> Path | None:
    if not icon:
        return None
    given = Path(icon)
    if given.is_absolute():
        candidates = [rootfs / str(given).lstrip("/")]
    else:
        stem = given.stem
        suffixes = (given.suffix,) if given.suffix else _EXTENSIONS
        candidates = [rootfs / "usr/share/pixmaps" / f"{stem}{suffix}" for suffix in suffixes]
        theme_roots = (
            rootfs / "usr/share/icons/hicolor",
            rootfs / "usr/share/icons/Fedora",
            rootfs / "var/lib/flatpak/exports/share/icons/hicolor",
            _home() / ".local/share/flatpak/exports/share/icons/hicolor",
        )
        for theme_root in theme_roots:
            for size in ("scalable/apps", "256x256/apps", "128x128/apps", "64x64/apps", "48x48/apps", "32x32/apps", "apps"):
                candidates.extend(theme_root.glob(f"{size}/{stem}.*"))
    allowed_roots = (rootfs.resolve(), _home().resolve())
    for candidate in candidates:
        try:
            resolved = candidate.resolve(strict=True)
            if not any(resolved.is_relative_to(root) for root in allowed_roots):
                continue
            if resolved.suffix.lower() in _EXTENSIONS and resolved.is_file():
                return resolved
        except (OSError, ValueError):
            continue
    return None


def _desktop_launcher(rootfs: Path, source: Path, icons: Path) -> dict[str, object] | None:
    values = _parse_desktop(source)
    name = _display_name(values)
    if (values.get("Type") != "Application" or not name or not values.get("Exec")
            or values.get("Hidden", "false").lower() == "true"
            or values.get("NoDisplay", "false").lower() == "true"):
        return None
    relative = _guest_desktop_path(rootfs, source)
    if relative is None:
        return None
    app_id = hashlib.sha256(relative.encode()).hexdigest()[:20]
    icon_name = values.get("Icon", "applications-other")
    icon = _icon_source(rootfs, icon_name)
    if icon:
        icons.mkdir(parents=True, exist_ok=True)
        icon_name = f"cubelinux-subsystem-fedora-{app_id}"
        shutil.copy2(icon, icons / f"{icon_name}{icon.suffix.lower()}")
    return {"path": relative, "has_icon": bool(icon), "name": name}


def _pin_discover_launcher(launchers: list[dict[str, object]]) -> None:
    """Append the Fedora Discover launcher to the user's Plasma task manager."""
    discover = next(
        (
            item for item in launchers
            if str(item.get("name", "")).strip().casefold() == "discover"
            or Path(str(item.get("path", ""))).name == "org.kde.discover.desktop"
        ),
        None,
    )
    if not discover:
        return

    app_id = hashlib.sha256(str(discover["path"]).encode()).hexdigest()[:20]
    desktop_id = f"org.cubelinux.Subsystem.Fedora.{os.getuid()}.{app_id}.desktop"
    qdbus = shutil.which("qdbus6") or shutil.which("qdbus")
    if not qdbus:
        print("Subsystem: cannot pin Fedora Discover; the qdbus utility is unavailable.")
        return

    script = f"""
const launcher = "applications:{desktop_id}";
panelIds.forEach(function (panelId) {{
    const panel = panelById(panelId);
    if (!panel) return;
    panel.widgetIds.forEach(function (widgetId) {{
        const widget = panel.widgetById(widgetId);
        if (!widget || (widget.type !== "org.kde.plasma.taskmanager"
                && widget.type !== "org.kde.plasma.icontasks")) return;
        widget.currentConfigGroup = ["General"];
        const entries = String(widget.readConfig("launchers") || "")
            .split(",").map(function (entry) {{ return entry.trim(); }}).filter(Boolean);
        if (entries.indexOf(launcher) === -1) {{
            entries.push(launcher);
            widget.writeConfig("launchers", entries.join(","));
            widget.reloadConfig();
        }}
    }});
}});
"""
    try:
        result = subprocess.run(
            [
                qdbus,
                "org.kde.plasmashell",
                "/PlasmaShell",
                "org.kde.PlasmaShell.evaluateScript",
                script,
            ],
            capture_output=True,
            text=True,
            check=False,
            timeout=15,
        )
    except (OSError, subprocess.TimeoutExpired) as error:
        print(f"Subsystem: could not pin Fedora Discover to the taskbar: {error}")
        return
    if result.returncode:
        detail = result.stderr.strip() or result.stdout.strip() or f"exit status {result.returncode}"
        print(f"Subsystem: could not pin Fedora Discover to the taskbar: {detail}")


def _sync_system_launchers(rootfs: Path | None, launchers: list[dict[str, object]]) -> None:
    """Ask the constrained Polkit helper to publish root-owned menu wrappers."""
    pkexec = shutil.which("pkexec")
    helper = "/usr/libexec/cubelinux-subsystem-launcher-sync"
    if not pkexec or not Path(helper).is_file():
        if launchers:
            print("Subsystem: cannot publish Fedora application menu entries; launcher sync helper is unavailable.")
        return

    request = {
        "rootfs": str(rootfs.resolve()) if rootfs and rootfs.is_dir() else None,
        "launchers": [
            {"path": item["path"], "has_icon": item["has_icon"], "name": item["name"]}
            for item in launchers
        ],
    }
    try:
        result = subprocess.run(
            [pkexec, helper],
            input=json.dumps(request),
            capture_output=True,
            text=True,
            check=False,
            timeout=30,
        )
    except (OSError, subprocess.TimeoutExpired) as error:
        print(f"Subsystem: could not synchronize Fedora application menu entries: {error}")
        return
    if result.returncode:
        detail = result.stderr.strip() or result.stdout.strip() or f"exit status {result.returncode}"
        print(f"Subsystem: could not synchronize Fedora application menu entries: {detail}")
        return

    # The launchers live in a mounted subdirectory, so explicitly refresh the
    # KDE service cache after their files change instead of waiting for a watcher.
    cache_builder = shutil.which("kbuildsycoca6")
    if cache_builder:
        try:
            cache_result = subprocess.run(
                [cache_builder, "--noincremental"], capture_output=True, text=True, check=False, timeout=30
            )
        except (OSError, subprocess.TimeoutExpired) as error:
            print(f"Subsystem: could not refresh the KDE application menu cache: {error}")
        else:
            if cache_result.returncode:
                detail = cache_result.stderr.strip() or cache_result.stdout.strip()
                print(f"Subsystem: could not refresh the KDE application menu cache: {detail}")

    _pin_discover_launcher(launchers)


def discover_apps() -> None:
    """Refresh generated host launchers from the Fedora root filesystem."""
    rootfs = _rootfs_path()
    legacy_output = _applications_dir()
    icon_output = Path(os.environ.get("XDG_DATA_HOME", Path.home() / ".local/share")) / "icons/hicolor/scalable/apps"
    live: list[dict[str, object]] = []
    for source in _app_sources(rootfs):
        launcher = _desktop_launcher(rootfs, source, icon_output)
        if launcher:
            live.append(launcher)
    if legacy_output.is_dir():
        for launcher in legacy_output.glob("org.cubelinux.Subsystem.Fedora.*.desktop"):
            try:
                marked = _MARKER in launcher.read_text(encoding="utf-8", errors="replace")
            except OSError:
                marked = False
            if marked:
                launcher.unlink(missing_ok=True)
    live_ids = {
        hashlib.sha256(str(item["path"]).encode()).hexdigest()[:20]
        for item in live
    }
    if icon_output.is_dir():
        for icon_file in icon_output.glob("cubelinux-subsystem-fedora-*"):
            app_id = icon_file.stem.removeprefix("cubelinux-subsystem-fedora-")
            if app_id not in live_ids:
                icon_file.unlink(missing_ok=True)
    _sync_system_launchers(rootfs if rootfs.is_dir() else None, live)


def clear_apps() -> None:
    """Remove generated host launchers and icons after Fedora is destroyed."""
    legacy_output = _applications_dir()
    if legacy_output.is_dir():
        for launcher in legacy_output.glob("org.cubelinux.Subsystem.Fedora.*.desktop"):
            try:
                if _MARKER in launcher.read_text(encoding="utf-8", errors="replace"):
                    launcher.unlink(missing_ok=True)
            except OSError as error:
                print(f"Subsystem: could not remove Fedora launcher {launcher}: {error}")

    icon_output = Path(os.environ.get("XDG_DATA_HOME", Path.home() / ".local/share")) / "icons/hicolor/scalable/apps"
    if icon_output.is_dir():
        for icon_file in icon_output.glob("cubelinux-subsystem-fedora-*"):
            try:
                icon_file.unlink(missing_ok=True)
            except OSError as error:
                print(f"Subsystem: could not remove Fedora launcher icon {icon_file}: {error}")

    # The constrained helper removes only Subsystem launchers owned by this user.
    _sync_system_launchers(None, [])


def watch_apps(interval: float = 4.0) -> None:
    """Keep host launcher entries synchronized while the desktop session runs."""
    fingerprint: tuple[tuple[str, int, int, int], ...] | None = None
    forwarding = PortForwardingMonitor()
    try:
        while True:
            rootfs = _rootfs_path()
            current: list[tuple[str, int, int, int]] = []
            try:
                rootfs_stat = rootfs.stat()
            except OSError:
                current.append(("@rootfs", -1, -1, -1))
            else:
                # Recreating the same image can restore desktop files with
                # identical paths, mtimes, and sizes. Include the rootfs
                # identity so that a fast destroy/recreate is still noticed.
                current.append((
                    "@rootfs",
                    rootfs_stat.st_dev,
                    rootfs_stat.st_ino,
                    rootfs_stat.st_ctime_ns,
                ))
            for source in _app_sources(rootfs):
                try:
                    stat = source.stat()
                    resolved_source = source.resolve(strict=True)
                except (OSError, RuntimeError):
                    continue
                current.append((
                    f"{source}\0{resolved_source}",
                    stat.st_dev,
                    stat.st_mtime_ns,
                    stat.st_size,
                ))
            current_fingerprint = tuple(current)
            if current_fingerprint != fingerprint:
                discover_apps()
                fingerprint = current_fingerprint
            forwarding.refresh()
            time.sleep(interval)
    finally:
        forwarding.close()
