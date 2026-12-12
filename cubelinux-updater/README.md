# cubelinux Updater

The cubelinux Updater checks for and installs operating system updates built
from the cubelinux bootc image. The desktop application and update controller
are written in C++ with Qt 6. Its existing Qt Quick and KDE Kirigami screens
remain in `qml/`; the tray uses KDE Frameworks' KStatusNotifierItem.

## Update flow

The updater starts in the background with the KDE session. After the desktop
has settled, it checks for updates and repeats the check daily. The first
automatic check is deferred during the temporary Plasma Setup session until
`/etc/plasma-setup-done` exists. The check fetches image metadata. When an
update is available, the tray icon stays visible and a desktop notification
lets you know. The updater downloads and stages an update automatically on an
unmetered NetworkManager connection. On a metered or unknown connection, it
waits and shows the update in the Updater app; selecting **Download update**
starts the download immediately. A failed download leaves the current system
running and can be retried from the app.

When background staging finishes, a desktop notification appears and the tray
indicator stays visible until you restart. Select **Restart now** in Updater
and confirm to boot into the staged image; the updater never restarts the PC by
itself. It verifies the current image on the next login. The app shows
plain-language progress and errors, a download percentage when bootc reports
byte totals, and image version and build-date details when available. The
release-notes link opens the cubelinux image releases page.

## Privileged operations

The desktop app requests only three fixed operations from the root-owned
`/usr/libexec/cubelinux-updater-helper`: check for an update, download the
current update, and apply the staged update while restarting. Other bootc
commands and extra arguments are rejected. Polkit authorizes these operations
for an active local session whose user belongs to the `wheel` administrator
group.

The updater process stays in the KDE session to perform scheduled checks. Its
system-tray item is passive while current and appears when an update needs
attention. Closing its window hides it; the tray menu can reopen it.
Diagnostics are written to
`~/.local/state/cubelinux-updater/cubelinux-updater.log`.

The **About Updater** page shows app, Qt, KDE Frameworks, Plasma, operating
system, kernel, and architecture versions.

## Source and image build

- `native/` contains the C++ application, update controller, session
  activation, logging, and tray implementation.
- `qml/` contains the production interface used by both normal and preview runs.
- `bin/cubelinux-updater-helper` is the fixed-operation shell helper used by
  Polkit; it is not a Python application runtime.
- `component.toml` declares the QML assets, desktop integration, Polkit policy,
  and KDE runtime package.

The image build compiles the updater in an intermediate Fedora build stage
using CMake, Qt 6 development packages, and
`kf6-kstatusnotifieritem-devel`. It copies the executable and QML assets into
the final image; compiler and development packages are not installed there.

For a native Fedora development build with the required Qt and KDE development
packages installed:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
```

Open the production interface with a sample controller state:

```sh
./build/cubelinux-updater --preview=available
```

Preview states are `ready`, `up-to-date`, `available`, `staged`, `checking`,
`downloading`, `preparing`, and `error`. Preview mode uses the production QML
screen and does not start the tray, call Polkit, or run bootc operations.

## Design direction

The interface should follow KDE's [Human Interface Guidelines](https://develop.kde.org/hig/)
while keeping cubelinux's identity. Prefer Kirigami and standard Qt/KDE
controls, familiar action placement, clear status and error messages,
keyboard access, accessible labels, and layouts that adapt to the window.

## License

Updater source code is licensed under GPL-3.0-or-later. See the repository's
[LICENSE](../LICENSE) and [COPYRIGHT](../COPYRIGHT). Third-party dependencies
retain their own licenses.
