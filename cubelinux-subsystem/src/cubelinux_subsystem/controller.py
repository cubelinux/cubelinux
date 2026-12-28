"""Qt controller for the local QEMU Subsystem VM."""

from PySide6.QtCore import Property, QObject, QThread, Signal, Slot

from . import vm_backend


class VmWorker(QThread):
    progress = Signal(str)
    succeeded = Signal(str, object)
    failed = Signal(str)

    def __init__(self, operation: str, payload: object = None, parent: QObject | None = None) -> None:
        super().__init__(parent)
        self.operation = operation
        self.payload = payload

    def run(self) -> None:
        try:
            result: object = None
            if self.operation == "setup":
                vm_backend.initialize(self.progress.emit)
            elif self.operation == "start":
                vm_backend.start(self.progress.emit)
            elif self.operation == "stop":
                vm_backend.stop()
            elif self.operation == "reset":
                vm_backend.reset(self.progress.emit)
            elif self.operation == "terminal":
                vm_backend.open_terminal()
            elif self.operation == "apps":
                result = vm_backend.list_apps()
            elif self.operation == "launch-app":
                result = vm_backend.launch_app(str(self.payload))
            elif self.operation == "share-files":
                result = vm_backend.share_files(list(self.payload or []))
            else:
                raise ValueError(f"Unknown VM operation: {self.operation}")
        except (vm_backend.SubsystemError, OSError, ValueError) as error:
            self.failed.emit(str(error))
        except Exception as error:  # Keep an unexpected failure visible to the user.
            self.failed.emit(f"Unexpected VM error: {error}")
        else:
            self.succeeded.emit(self.operation, result)


class SetupController(QObject):
    progressChanged = Signal()
    stateChanged = Signal()

    def __init__(self) -> None:
        super().__init__()
        self._worker: VmWorker | None = None
        self._busy = False
        self._progress = ""
        self._progress_title = ""
        self._progress_percent = -1
        self._vm_status = vm_backend.status()
        self._apps: list[dict[str, str]] = []
        self._apps_status = "Start the guest to discover and open its installed apps."
        self._apps_loaded = False

    @Property(str, notify=progressChanged)
    def progress(self) -> str:
        return self._progress

    @Property(str, notify=progressChanged)
    def progressTitle(self) -> str:
        return self._progress_title

    @Property(int, notify=progressChanged)
    def progressPercent(self) -> int:
        return self._progress_percent

    @Property(bool, notify=progressChanged)
    def setupComplete(self) -> bool:
        return self._progress_title == "Setup complete"

    @Property(bool, notify=progressChanged)
    def setupFailed(self) -> bool:
        return self._progress_title == "Setup failed"

    @Property(bool, notify=stateChanged)
    def busy(self) -> bool:
        return self._busy

    @Property(bool, notify=stateChanged)
    def ready(self) -> bool:
        return vm_backend.is_initialized()

    @Property(bool, notify=stateChanged)
    def vmRunning(self) -> bool:
        return self._vm_status == "running"

    @Property(str, notify=stateChanged)
    def vmStatus(self) -> str:
        return self._vm_status

    @Property(list, notify=stateChanged)
    def apps(self) -> list[dict[str, str]]:
        return self._apps

    @Property(str, notify=stateChanged)
    def appsStatus(self) -> str:
        return self._apps_status

    @Property(bool, notify=stateChanged)
    def appsLoaded(self) -> bool:
        return self._apps_loaded

    @Property(str, notify=stateChanged)
    def vmAcceleration(self) -> str:
        return vm_backend.acceleration()

    @Property(str, notify=stateChanged)
    def vmGraphics(self) -> str:
        return vm_backend.gpu_mode()

    @Slot()
    def refreshStatus(self) -> None:
        current = vm_backend.status()
        if current != self._vm_status:
            self._vm_status = current
            self.stateChanged.emit()
        if current == "running" and not self._apps_loaded and not self._busy:
            self.refreshApps()

    @Slot()
    def setup(self) -> None:
        if self._busy or self.ready:
            return
        self._start_worker("setup")

    @Slot()
    def startVm(self) -> None:
        if self._busy or not self.ready or self.vmRunning:
            return
        self._start_worker("start")

    @Slot()
    def stopVm(self) -> None:
        if self._busy or not self.vmRunning:
            return
        self._start_worker("stop")

    @Slot()
    def openTerminal(self) -> None:
        if self._busy or not self.ready:
            return
        self._start_worker("terminal")

    @Slot()
    def resetVm(self) -> None:
        if self._busy or not self.ready:
            return
        self._start_worker("reset")

    @Slot()
    def refreshApps(self) -> None:
        if self._busy or not self.ready or not self.vmRunning:
            return
        self._start_worker("apps")

    @Slot(str)
    def launchApp(self, app_id: str) -> None:
        if self._busy or not self.ready or not self.vmRunning or not app_id:
            return
        self._start_worker("launch-app", app_id)

    @Slot("QVariantList")
    def shareFiles(self, paths: list[object]) -> None:
        if self._busy or not self.ready or not self.vmRunning or not paths:
            return
        self._start_worker("share-files", [str(path) for path in paths])

    def _start_worker(self, operation: str, payload: object = None) -> None:
        self._busy = True
        self._progress = {
            "setup": "Preparing the local VM",
            "start": "Starting the virtual machine",
            "stop": "Stopping the virtual machine",
            "terminal": "Opening the terminal",
            "reset": "Replacing the virtual machine from the bundled guest image",
            "apps": "Loading installed guest apps",
            "launch-app": "Opening guest app",
            "share-files": "Copying files to the guest",
        }[operation]
        self._progress_title = {
            "setup": "Setting up Linux",
            "start": "Starting Linux",
            "stop": "Stopping Linux",
            "terminal": "Opening terminal",
            "reset": "Recreating Linux",
            "apps": "Loading guest apps",
            "launch-app": "Opening guest app",
            "share-files": "Copying files to the guest",
        }[operation]
        self._progress_percent = -1
        self.progressChanged.emit()
        self.stateChanged.emit()
        self._worker = VmWorker(operation, payload, self)
        self._worker.progress.connect(self._set_progress)
        self._worker.succeeded.connect(self._succeeded)
        self._worker.failed.connect(self._failed)
        self._worker.finished.connect(self._finished)
        self._worker.start()

    @Slot(str)
    def _set_progress(self, message: str) -> None:
        self._progress = message
        self.progressChanged.emit()

    @Slot(str, object)
    def _succeeded(self, operation: str, result: object) -> None:
        messages = {
            "setup": "Your private VM storage is ready. The Fedora guest image is already on this device.",
            "start": "The virtual machine is running.",
            "stop": "The virtual machine has stopped.",
            "terminal": "Konsole opened for the guest terminal.",
            "reset": "A new VM was created from the guest image included with this cubelinux version.",
            "apps": "Installed guest applications are ready to open.",
            "launch-app": str(result or "Guest app launched."),
            "share-files": str(result or "Files copied to the guest."),
        }
        self._progress = messages[operation]
        if operation == "apps":
            self._apps = list(result) if isinstance(result, list) else []
            self._apps_status = (
                f"{len(self._apps)} installed application(s)."
                if self._apps
                else "No launchable desktop applications are installed in the guest yet."
            )
            self._apps_loaded = True
        self._progress_title = "Setup complete" if operation == "setup" else ""
        self._progress_percent = 100 if operation == "setup" else -1
        self._vm_status = vm_backend.status()
        if operation in {"start", "stop", "reset"}:
            self._apps = []
            self._apps_loaded = False
            self._apps_status = (
                "Loading installed guest applications..."
                if self._vm_status == "running"
                else "Start the guest to discover and open its installed apps."
            )
        self.progressChanged.emit()
        self.stateChanged.emit()

    @Slot(str)
    def _failed(self, message: str) -> None:
        self._progress = message
        self._progress_title = "Setup failed" if self._worker and self._worker.operation == "setup" else "Operation failed"
        if self._worker and self._worker.operation == "apps":
            self._apps_status = message
            self._apps_loaded = True
        self._progress_percent = -1
        self._vm_status = vm_backend.status()
        self.progressChanged.emit()
        self.stateChanged.emit()

    @Slot()
    def _finished(self) -> None:
        self._busy = False
        self._worker = None
        self.stateChanged.emit()
