# cubelinux-vshell

`cubelinux-vshell` is the command and application ID for Linux Subsystem and its
persistent Fedora® LXC environment on the cubelinux Fedora bootc desktop host.

## Qt and KDE stack

Linux Subsystem's setup application, controller, LXC backend, and privileged
helpers are written in C++ with Qt 6. Its existing Qt Quick/QML screens use
KDE Kirigami and the KDE Qt Quick Controls style. The same C++ executable
provides the desktop app, command-line operations, host setup helper, and
validated launcher-sync helper.

## Design direction

The interface should follow KDE's [Human Interface Guidelines](https://develop.kde.org/hig/)
strongly while keeping cubelinux's own identity. Prefer Kirigami and standard
Qt/KDE controls, familiar action placement, clear status and error messages,
keyboard access, accessible labels, and translatable user-facing text. Adapt
layouts to the window instead of relying on fixed positioning. Use cubelinux
names and visual assets; do not imply that Linux Subsystem is an official KDE
product.

The wizard downloads the cubelinux Runtime OCI image, creates an unprivileged
container, and shares the signed-in user's home folder automatically.
slirp4netns gives the container outbound connectivity without a host bridge,
DHCP server, or veth permission. When Plasma Setup creates the desktop account, a system hook
allocates that account's subordinate IDs, so a fresh installation does not
need another administrator password prompt in Linux Subsystem. Existing accounts
without this provisioning can use the one-time administrator setup for those IDs.
The old `lxc-net` bridge service is not used and is gated off, including when an
older image left it enabled. Existing Fedora environments switch from their old
veth configuration the next time VShell starts them.
Programs in the container can read and modify files in the shared home folder.
The host user's XDG runtime directory is recursively mounted at
`/mnt/vshell-host-runtime` so guest applications can access the host's
Wayland/XWayland, D-Bus, and PipeWire/PulseAudio sockets. VShell also exposes
that directory inside the guest at its original host path, usually
`/run/user/1000`. This lets Flatpak resolve absolute runtime paths returned by
the host session helper and document portal. The host X11 directory is mounted
outside the guest's `/tmp` and linked back after Fedora mounts its temporary
filesystem there. The container user is mapped to the desktop user's host ID,
so those sockets accept connections as that user.

When the host exposes DRM devices, VShell passes through readable and writable
Intel (`0x8086`) or AMD (`0x1002`) integrated or discrete `/dev/dri/card*` and
`/dev/dri/renderD*` nodes. It adds matching per-device cgroup permissions; it
does not expose NVIDIA or other GPU devices. The Runtime includes Mesa OpenGL
and Vulkan drivers. If no supported device is available, applications can use
Mesa software rendering (llvmpipe for OpenGL and lavapipe for Vulkan). This
also applies when cubelinux runs in a VM: accelerated graphics are available
only if the VM exposes a supported Intel or AMD DRM device to the host OS.
Some Flatpak apps may need the `dri` device permission enabled in their
Flatpak settings to use an exposed GPU.

Open the cubelinux Runtime card's menu and choose **Environment settings** to
view the home folder share, add other host folders, and manage forwarded ports.
Additional folders are mounted read-write under
`/mnt/vshell-shares/` inside Fedora, subject to the host folder's permissions.
Changing folder shares restarts Fedora when it is running so LXC can apply the
updated mounts. Destroying Fedora also removes its additional folder-share
settings.

Install graphical applications inside Fedora with DNF or Flatpak. VShell
discovers DNF desktop entries and system or current-user Flatpak exports, then
adds matching launchers to the host application menu
with “(Fedora)” in the name. A narrowly scoped Polkit helper publishes
root-owned wrapper entries in `/usr/local/share/applications/cubelinux`, so KDE
Kiosk can keep user-created application entries out of Kickoff while these
VShell entries remain available. A boot-time bind mount stores this reserved
directory under writable `/var/lib/cubelinux-vshell/applications`, because the
bootc host image root is read-only. The helper creates a fixed
`cubelinux-vshell launch-app` command for each validated Fedora desktop-entry
path; it never copies the guest entry's `Exec` command onto the host. The KDE
session watcher refreshes those entries after packages are installed or
removed, and each launcher starts the app inside the Fedora container with the
host display/audio sockets and session environment. For example, install `vlc`;
the Fedora launcher will appear in the host menu. Terminal-launched programs
continue to work as before. Current-user Flatpak launchers are read from the
shared home folder; VShell publishes a root-owned host wrapper, so KDE Kiosk
does not need to permit launchers from the user's writable applications folder.
When Fedora Discover is available, VShell also adds its launcher to the host
Plasma taskbar's pinned applications.

While the KDE desktop session is running, its VShell watcher discovers Fedora
TCP services listening on the container network interface at ports 1024 and
above and forwards them to the host at `localhost:<port>` through slirp4netns.
Services bound only to Fedora's loopback address are not forwarded. Each
forwarded port has its own **Expose to public** option, off by default. slirp4netns
keeps these host-forwarding rules itself; VShell does not run a separate host TCP
proxy. The guest cannot connect to services bound only to the host's loopback.
Enabling it binds that port on all host IPv4 interfaces; the host firewall
still controls incoming connections, and VShell does not change firewall
rules. Ports below 1024 are not forwarded automatically, and manual forwarding
rules are not implemented yet.

VShell brands the environment as cubelinux Runtime and displays the cubelinux
icon. The runtime is based on Fedora Linux 44. The About page includes Fedora
trademark attribution and states that VShell and cubelinux are not affiliated
with or endorsed by the Fedora Project or Red Hat.

The container runs as an unprivileged user namespace. Container root maps to
subordinate host IDs; the Fedora login user maps to the desktop user's own ID
so the shared home folder remains writable. The container has a persistent
root filesystem under `~/.local/share/vshell/containers`. That existing data
location and LXC container name stay unchanged so configured environments are
preserved when the command is renamed.

VShell is a tightly integrated workspace, not a desktop-app sandbox. Programs
inside Fedora can access the shared home folder and the host user's display,
audio, and session-bus sockets.

## Image source

New environments use the cubelinux Runtime OCI image from
[`ghcr.io/cubelinux/cubelinux-vshell-runtime:main`](https://github.com/orgs/cubelinux/packages/container/package/cubelinux-vshell-runtime).
It is based on Fedora 44 and includes Flatpak, KDE Discover, systemd, D-Bus,
and account tools. LXC imports the image into the existing `vshell` container
location. The resulting filesystem stays mutable; VShell does not mount it
read-only. It keeps the same guest user, shared home, network, desktop sockets,
application launchers, and port forwarding setup. The image includes Flatpak and
Discover's Flatpak backend. For nested Flatpak sandboxes, VShell mounts a second
clean procfs at `/proc2` so Bubblewrap can mount the sandbox's `/proc`. It also
binds `/proc2/sys/user` over `/proc/sys/user` so Bubblewrap can set
`user.max_user_namespaces` while disabling further user namespaces. The rest of
the sysctl tree keeps LXC's existing `proc:mixed` policy. Existing containers
are migrated away from the ineffective `proc:rw` workaround and updated to use
these mounts; VShell restarts a running container when needed to apply the
configuration.

## Use

Open **Linux Subsystem** from the application menu and follow the short wizard.
Once setup completes, choose **Open terminal** to open the bundled Konsole in
the Fedora Virtual Shell. Konsole's system default is locked to VShell, its
settings menu is disabled, and no separate host-shell profile is added. The
application menu provides a dedicated **Konsole (Fedora Virtual Shell)** entry
that opens the same profile. If the environment is not set up yet, this entry
opens the setup window directly without briefly opening an empty Konsole. If
the environment exists but is stopped, Konsole starts it when opening the
profile. KDE Kiosk hides Konsole's stock launcher, which requests general shell
access.

Closing Linux Subsystem while setup or destruction is running hides its window while
the operation continues. Open **Linux Subsystem** to bring the progress window
back. If the operation finishes successfully while hidden,
the app exits; if it fails, the window reopens with the error.

The installed `cubelinux-vshell` command also supports these operations:

```sh
cubelinux-vshell status
cubelinux-vshell enter
cubelinux-vshell stop
```

`cubelinux-vshell enter` starts the container if needed and opens a login shell
as the mapped Fedora user. The container user has passwordless `sudo` inside
the unprivileged container only. `cubelinux-vshell stop` shuts down the
persistent container. Use **Destroy cubelinux Runtime** in Linux Subsystem to
permanently delete the container, including installed packages, container
settings, and files stored in its filesystem. The shared host home folder
remains untouched. After destruction, Linux
Subsystem returns to its setup wizard; use it to create a new environment when
you are ready. Creating a new environment pulls the current `main` Runtime image
from GHCR, so setup after destroying the environment requires an internet
connection.
Open **About Linux Subsystem** from the right-side application menu to see the
app version, project links, Qt, KDE Frameworks/Kirigami, Plasma, distribution,
kernel, and architecture versions.

## Native build and preview

The image build compiles the application in an intermediate Fedora build stage
with CMake, Qt 6, and the required compiler packages. Those development
packages are not installed in the final image. For a Fedora development system
with Qt 6 and KDE Kirigami runtime/development dependencies installed:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
```

Open the UI-only preview with:

```sh
./build/cubelinux-vshell --preview
```

The preview uses an in-memory C++ controller and does not call LXC, check
network connectivity, or change system settings. It loads the shared Kirigami
setup, overview, and settings screens used by the desktop app, so the preview
requires KDE Kirigami to be installed.

`native/` contains the C++ application, controller, container backend, and
privileged helpers. `qml/` contains the production screens and the shared-screen
preview entry point.
`bin/cubelinux-vshell-useradd-hook` is a small shell entry point to the native
host-setup helper; the image builder's Python scripts are separate build-time
tools and are not part of the app runtime.

See the [KDE Human Interface Guidelines](https://develop.kde.org/hig/) for
interface guidance.

## License

VShell's original source code is licensed under GPL-3.0-or-later. See the
repository's [LICENSE](../LICENSE) and [COPYRIGHT](../COPYRIGHT). Third-party
dependencies and bundled software retain their own licenses.
