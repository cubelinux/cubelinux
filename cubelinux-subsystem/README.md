# cubelinux Subsystem

cubelinux Subsystem runs a Fedora bootc guest as a local QEMU virtual machine.
It does not use LXC or a container runtime on the host.

## First setup

The cubelinux system image contains the read-only guest QCOW2. First setup
copies that image into the user's data directory, creates a writable QCOW2
overlay, and builds a small NoCloud seed disk. These steps use local files and
do not download the guest image. The guest account and serial-console
auto-login are configured at first boot from that local seed.

The per-user VM is stored at:

```text
${XDG_DATA_HOME:-~/.local/share}/cubelinux-subsystem/instances/default/
```

`system.qcow2` contains the guest's writable changes. The copied base image,
firmware variables, and seed disk are kept beside it. Removing this
directory removes the VM and its guest files.

The app's **Recreate VM** action stops the guest, removes that per-user
instance, and creates a new one from the guest template bundled with the
currently installed cubelinux image. It permanently deletes guest apps,
settings, and files after a confirmation.

## VM access

QEMU runs without host root access. The VM uses UEFI firmware from Fedora,
virtio storage and networking, QEMU user-mode NAT, and a private VSOCK device.
Konsole attaches to a private QEMU serial socket and opens the guest's local
serial login. The guest does not need an SSH server, and there is no inbound
network port forwarding. The VM can still use QEMU's NAT for outbound network
access. No host folders or desktop sockets are mounted into the guest.

## Guest application windows

The host and guest use Waypipe over VSOCK to show supported guest Wayland apps
as individual windows in the host desktop. The guest has no Xwayland package;
the launcher starts apps with Wayland backends. QEMU exposes a VirtIO GPU and
uses VirGL through EGL headless rendering when a host render node is available.
If the host cannot start the VirGL device, QEMU falls back to the 2D VirtIO GPU.

Start the VM from a Wayland desktop session. Subsystem loads the installed
guest `.desktop` entries when the VM is ready; choose **Refresh apps** to
update the list later. Select an app to open it on the host desktop. Text
clipboard and Wayland drag-and-drop protocol traffic use the Waypipe
connection. Host file paths are not mounted into the guest: use **Share files**
or drop files on the Subsystem share area to copy them into
`~/Downloads/Shared from cubelinux` in the guest. The app can then open the
guest copy. This keeps the host home directory private.

The share action is a file copy, not a live shared-folder mount. It also does
not promise that every application can use every clipboard MIME type or file
manager portal. Test the target app with text, images, and file uploads before
depending on those formats.

The application supports these commands:

```text
cubelinux-subsystem init
cubelinux-subsystem status
cubelinux-subsystem start
cubelinux-subsystem open-terminal
cubelinux-subsystem stop
```

KVM acceleration is used when the desktop user can access `/dev/kvm`; QEMU's
software accelerator is used otherwise. Software mode is slower. When cubelinux
runs inside another VM, the outer hypervisor must expose nested virtualization
for the guest VM to use KVM.

## Flatpak status

The guest runtime includes Flatpak and Discover's Flatpak backend. Apps
installed in the guest are discovered from their desktop entries and launched
through Waypipe. The VM has its own Fedora kernel and procfs; the removed LXC
`/proc2`, procfs bind, and sysctl workarounds are not part of this design.
Flatpak sandbox startup and portal-based file choosers still need validation
inside the built guest image.

## Included guest image

`cubelinux-image/config/image.toml` selects an unchunked `bootc-<ref>` runtime
OCI tag. The runtime workflow publishes that alias from its original Buildx
manifest before chunking the regular package-distribution tags. The main image
workflow resolves the alias, records the resulting OCI digest and source commit,
builds the runtime's bootable QCOW2 from that exact pulled image, verifies it,
and stages it under `/usr/lib/cubelinux-subsystem/images/` before publishing
the cubelinux image. The guest image is therefore present before the host is
installed, including on offline setup.

To update the guest template, build and publish the runtime repository first,
then update `image_ref` in the main image config to the desired tag. The main
workflow records the resolved digest and builds the guest disk from the image
that tag selected during that run; it does not pull the runtime again after
producing the disk.

Each existing per-user VM continues to use the base image it was created from.
The bundled guest image in a later cubelinux update is used when a new VM is
created. An in-place VM-template replacement flow is not part of this initial
QEMU implementation.
