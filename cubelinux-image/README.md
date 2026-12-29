<p align="center">
  <img src="https://pub-eb590fbfc3074776ad4199c13b93d722.r2.dev/logo/icon.svg" alt="cubelinux logo" width="240">
</p>

<h1 align="center">cubelinux</h1>

<p align="center">A KDE Plasma desktop built for everyday computing.</p>

[![Build cubelinux image and VM disks](https://github.com/cubelinux/cubelinux/actions/workflows/image-and-release.yml/badge.svg)](https://github.com/cubelinux/cubelinux/actions/workflows/image-and-release.yml)

## About cubelinux

cubelinux brings a complete desktop experience together in one operating
system. It starts with a first boot setup to create your user, then opens into
the restricted KDE Plasma desktop.

The system includes an updater for checking and downloading cubelinux image
updates. When an update is ready, restart to complete the installation.

This kiosk experiment removes Flatpak and KDE Discover from the host image and
includes Dolphin for file management, pinned to the taskbar for new Plasma
profiles. KDE Kiosk disables shell access and Run Command, locks desktop
customization, and restricts user-defined application
launchers and autostart entries. Patched KIO blocks launching executable files
and user-created desktop launchers. Dolphin's terminal actions stay unavailable
while shell access is disabled. The Subsystem app opens a terminal into a
locally bundled Fedora QEMU virtual machine. These are exploratory desktop
restrictions, not an operating-system security boundary.

Linux Subsystem provides persistent guest storage and terminal access to that
Fedora virtual machine. The guest QCOW2 is included in the cubelinux image so
first setup works without downloading a VM template.

## System foundation

cubelinux is based on Fedora and built with bootc. The operating system is
delivered and updated as a complete system image.

### Monorepo layout

Image assembly, the updater, and Subsystem live in one repository. Component
sources stay in their own top-level directories, and the image builder stages
only the files declared by each component manifest.

```text
cubelinux/
|-- .github/workflows/image-and-release.yml
|-- cubelinux-image/
|   |-- bootc/kargs.d/                 # Shared bootc kernel arguments
|   |-- config/                        # Base image, packages, Plasma defaults
|   |-- patches/                       # Downstream patches for image packages
|   |-- scripts/                       # Prepare, build, and verify image contents
|   |-- tests/                         # Image-builder unit tests
|   |-- Containerfile
|   `-- README.md
|-- cubelinux-updater/                 # Python/PySide6 updater, QML, and component.toml
`-- cubelinux-subsystem/                  # Python/PySide6 QEMU VM manager and component.toml
```

### What belongs where

- **`cubelinux-image/config/image.toml`** is the source of truth for the Fedora
  base image, shared packages, separately grouped firmware packages, distro
  branding, and included local components.
  The image build renders `distro.logo.url` as a 64px launcher icon and a 256px
  About page icon. It downloads `distro.plymouth_logo.url` and converts that
  SVG into the PNG watermark included in the initramfs.
- **`cubelinux-image/config/plasma/`** holds shared Plasma defaults. The Breeze
  applet setup defaults brand Kickoff and remove the Discover taskbar pin while
  pinning Dolphin as Plasma creates the initial panel for a new profile. They
  do not rewrite existing user profiles. Keep the selected global theme in
  `kdeglobals`.
- **`cubelinux-updater/component.toml`** and **`cubelinux-subsystem/component.toml`**
  describe each app's image contribution:
  packages it needs and files to install with their source path, destination,
  and mode. Components can also declare
  HTTPS downloads for assets that should only enter the image during builds.
  Keep each app's code and local assets in its own top-level folder.
- **`cubelinux-image/Containerfile`** contains shared image build operations.
  Declare component files and runtime packages in the component manifest.
  The updater and Linux Subsystem are installed from their component manifests;
  their Python modules and launchers are staged directly into the image. The
  Qt runtime is declared as an image package and no app compiler stage is used.
  The build stages and verifies the Subsystem guest QCOW2 selected by its
  configured unchunked bootc runtime tag before the Containerfile copies the
  prepared root filesystem into the image.
  It also builds the installed KF6 KIO subpackages from the matching Fedora
  source RPM with the cubelinux kiosk
  launch policy patch in an intermediate stage, then installs those patched
  RPMs into the image.
- **`cubelinux-image/scripts/prepare_image.py`** validates configuration and
  manifests and creates `.image-build/`. That directory is generated and ignored
  by Git; do not edit or commit it.
- **`cubelinux-image/scripts/configure_distro.py`** applies the configured
  operating-system identity and logo. Keep distro branding values in
  `cubelinux-image/config/image.toml`.
- **`cubelinux-image/scripts/configure_plasma.py`** merges checked-in KDE
  defaults into the image during the build and applies the experimental Kiosk
  restrictions while preserving Fedora's other profile settings. The image's
  KF6 KIO patch permits root-owned desktop entries from system application
  directories while `run_desktop_files` is disabled, so user-created launchers
  remain blocked. It also blocks launching executable binaries such as AppImages
  and executable scripts through KIO's file-opening path.
- **`cubelinux-image/bootc/` and `cubelinux-image/config/`** hold settings
  shared by the base system and desktop, not files owned by one app.

The updater and Linux Subsystem desktop applications and backends use Python,
PySide6, and Qt Quick/QML. Their Python modules and QML screens live under each
app's `src/` directory and are installed by the component manifests. Python
scripts under `cubelinux-image/scripts/` remain image assembly and verification
tools.

Component manifests currently support files under `/usr` or `/etc`, package
names, and systemd unit names. Sources must be relative to the component folder.
Use explicit entries and avoid adding installer scripts or arbitrary commands
to the image configuration.

### Adding or updating a component

1. Update the app and its `component.toml` in `cubelinux-updater/` or
   `cubelinux-subsystem/`.
2. The image workflow runs automatically when a component folder changes.
3. `cubelinux-image/config/image.toml` selects components by local path. Remove
   its `[[components]]` entry to exclude a component from the image.

### Run image-builder tests

Run these commands from the `cubelinux-image/` directory. The unit tests use
Python's standard library and do not build the Fedora image or require network
access:

```sh
python3 -m unittest discover -s tests -v
```

They cover component file and asset staging, executable modes, optional
component omission, safe destinations, distro `os-release` replacement, logo
rasterization, and the Subsystem guest image metadata and checksum.
These are fast unit tests that use temporary files.

The GitHub image workflow builds the configured unchunked Subsystem bootc tag
into a QCOW2, checks its source revision label, format, and architecture, and
records its resolved OCI digest, source commit, disk SHA-256, disk sizes, and
`cloud-init` and `systemd` package versions with the disk. The completed root
filesystem verifier checks that guest disk before the BuildKit image build. The workflow
then rechunks the host image by
RPM content before publishing the final OCI image to GHCR. For successful pushes and manual runs, a dependent
job uses Fedora Image Builder to create a generic RAW disk image and converts
it to a dynamically allocated VHDX. It compresses both disks with Zstandard
and uploads them as separate commit-named `cubelinux-raw-*` and
`cubelinux-vhdx-*` artifacts. Each artifact includes its compressed disk,
SHA-256 checksum, and build metadata; artifacts are retained for 90 days. After
downloading and extracting an artifact, verify and decompress the RAW disk with
commands like these:

```sh
sha256sum -c cubelinux-<commit>.raw.zst.sha256
zstd -d cubelinux-<commit>.raw.zst -o cubelinux.raw
```

Use the matching `.vhdx.zst` filename and checksum for a VHDX download.
Decompression needs enough free space for the full virtual disk size. Stable
package layers can be reused by bootc clients
when another package changes. The published layers use standard OCI zstd
compression; the workflow does not enable the separate `zstd:chunked` format,
which is not currently supported by every bootc storage backend. The workflow
checks
`/usr/lib/os-release`, the configured logo, KDE's distro settings, all staged
component files, and the bundled Subsystem guest disk against the build inputs.
The image is never started, so its desktop services do not run during verification.

For the KF6 KIO kiosk patch, the image build downloads the source RPM matching
the KIO package installed in its build stage. Before producing patched RPMs,
it prepares that source, checks that the launcher guards are still present,
compiles the policy helper against the prepared source, and runs regression
cases for trusted system launchers, user-owned files, writable files and
directories, paths outside application directories, invalid extensions, and
symlinks. A failed check or KIO RPM build fails the image build, so final image
tags are not published.

Pull requests run an uncached full image build without publishing. A weekly
uncached build also checks the current Fedora package set and does not publish
an image. Push and manual runs publish only after the KIO checks, RPM build,
and completed-filesystem verification pass. To require this gate before
merging, configure the image workflow check as required in the repository's
branch protection or ruleset settings. These checks cover the patch's source
contract, helper behavior, compilation, and image contents; they do not
replace booting and testing the desktop on real or virtual hardware.

To inspect a locally built image, first run image preparation and build it with
Docker, then run:

```sh
python3 scripts/verify_image.py --image cubelinux:test
```

## Learn more

Visit [cubelinux.github.io](https://cubelinux.github.io) for more information.

## License

Original cubelinux image-builder source and configuration are licensed under
GPL-3.0-or-later; see the repository's [LICENSE](../LICENSE) and
[COPYRIGHT](../COPYRIGHT). Software included in a built image is distributed
under the license applicable to each component; this project license does not
change those terms.
