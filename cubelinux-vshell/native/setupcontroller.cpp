#include "setupcontroller.h"
#include "vshellbackend.h"

#include <QDir>
#include <QEventLoop>
#include <QFileDialog>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QTimer>
#include <QThread>
#include <QUrl>

#include <exception>
#include <utility>

namespace {
class OperationWorker final : public QThread
{
    Q_OBJECT
public:
    OperationWorker(bool destroy, QObject *parent) : QThread(parent), m_destroy(destroy) {}
signals:
    void progress(const QString &message);
    void succeeded();
    void failed(const QString &message);
protected:
    void run() override
    {
        try {
            const VShell::Progress callback = [this](const QString &message) { emit progress(message); };
            if (m_destroy) VShell::destroyContainer(callback);
            else VShell::initialize(callback);
            emit succeeded();
        } catch (const std::exception &error) {
            emit failed(QString::fromUtf8(error.what()));
        } catch (...) {
            emit failed(QObject::tr("Unexpected setup error."));
        }
    }
private:
    bool m_destroy;
};

class FolderWorker final : public QThread
{
    Q_OBJECT
public:
    FolderWorker(QString action, QString value, QObject *parent)
        : QThread(parent), m_action(std::move(action)), m_value(std::move(value)) {}
signals:
    void progress(const QString &message);
    void succeeded(const QVariantList &folders);
    void failed(const QString &message);
protected:
    void run() override
    {
        try {
            const VShell::Progress callback = [this](const QString &message) { emit progress(message); };
            if (m_action == QLatin1String("add")) VShell::addSharedFolder(m_value, callback);
            else VShell::removeSharedFolder(m_value, callback);
            emit succeeded(VShell::listSharedFolders());
        } catch (const std::exception &error) {
            emit failed(QString::fromUtf8(error.what()));
        } catch (...) {
            emit failed(QObject::tr("Unexpected folder sharing error."));
        }
    }
private:
    QString m_action;
    QString m_value;
};

class ConnectivityWorker final : public QThread
{
    Q_OBJECT
public:
    explicit ConnectivityWorker(QObject *parent = nullptr) : QThread(parent) {}
signals:
    void succeeded();
    void failed(const QString &message);
protected:
    void run() override
    {
        QNetworkAccessManager manager;
        QNetworkRequest request(QUrl(QStringLiteral("https://ghcr.io/v2/")));
        request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("cubelinux-vshell"));
        request.setTransferTimeout(6000);
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
        QNetworkReply *reply = manager.get(request);
        QEventLoop loop;
        QTimer timer;
        timer.setSingleShot(true);
        connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        connect(&timer, &QTimer::timeout, &loop, [&] { reply->abort(); loop.quit(); });
        timer.start(6500);
        loop.exec();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QString error = reply->errorString();
        const auto networkError = reply->error();
        reply->deleteLater();
        if (status == 200 || status == 401) {
            emit succeeded();
        } else if (status > 0) {
            emit failed(QObject::tr("GHCR returned HTTP %1.").arg(status));
        } else {
            emit failed(error.isEmpty() || networkError == QNetworkReply::OperationCanceledError
                            ? QObject::tr("The connection to GHCR timed out.") : error);
        }
    }
};

QString titleForProgress(const QString &message)
{
    const QString text = message.toLower();
    const QList<QPair<QString, QString>> steps{
        {QStringLiteral("requesting one-time permission"), QObject::tr("Preparing rootless containers")},
        {QStringLiteral("checking your rootless container id mappings"), QObject::tr("Preparing your account")},
        {QStringLiteral("downloading the cubelinux runtime image"), QObject::tr("Downloading cubelinux Runtime")},
        {QStringLiteral("checking the cubelinux runtime image"), QObject::tr("Checking cubelinux Runtime")},
        {QStringLiteral("extracting the cubelinux runtime image"), QObject::tr("Extracting cubelinux Runtime")},
        {QStringLiteral("starting fedora for first-time setup"), QObject::tr("Starting cubelinux Runtime")},
        {QStringLiteral("connecting fedora to the network"), QObject::tr("Connecting Fedora to the network")},
        {QStringLiteral("preparing your fedora user and network"), QObject::tr("Preparing your Fedora account")},
        {QStringLiteral("sharing your home folder"), QObject::tr("Sharing your home folder")},
        {QStringLiteral("connecting fedora to your desktop"), QObject::tr("Connecting Fedora to your desktop")},
        {QStringLiteral("restarting fedora"), QObject::tr("Restarting Fedora")},
        {QStringLiteral("updating fedora's container settings"), QObject::tr("Updating container settings")},
        {QStringLiteral("destroying the fedora container"), QObject::tr("Destroying cubelinux Runtime")},
        {QStringLiteral("fedora virtual shell is ready"), QObject::tr("Setup complete")},
    };
    for (const auto &[marker, title] : steps)
        if (text.contains(marker)) return title;
    return {};
}
}

SetupController::SetupController(QObject *parent) : QObject(parent)
{
    try { m_sharedFolders = VShell::listSharedFolders(); }
    catch (const std::exception &error) {
        m_folderSharingMessage = QString::fromUtf8(error.what());
        m_folderSharingError = true;
    }
    try { m_forwardedPorts = VShell::listForwardedPorts(); } catch (...) { }
    m_portTimer = new QTimer(this);
    m_portTimer->setInterval(2000);
    connect(m_portTimer, &QTimer::timeout, this, &SetupController::refreshForwardedPorts);
    m_portTimer->start();
    refreshStatus();
}

SetupController::~SetupController()
{
    for (QThread *thread : {m_operationThread, m_folderThread, m_connectivityThread}) {
        if (thread && thread->isRunning()) {
            thread->requestInterruption();
            thread->wait();
        }
    }
}

bool SetupController::ready() const
{
    return m_destroying || VShell::isInitialized();
}

QString SetupController::sharedHomePath() const
{
    return QStringLiteral("/home/%1").arg(QDir::home().dirName());
}

void SetupController::refreshStatus()
{
    QString current = QStringLiteral("unknown");
    try { current = VShell::status(); } catch (...) { }
    if (current != m_containerStatus) {
        m_containerStatus = current;
        emit containerStatusChanged();
    }
}

void SetupController::checkInternet()
{
    if (m_connectivityThread && m_connectivityThread->isRunning()) return;
    setConnectivity(QStringLiteral("checking"));
    auto *worker = new ConnectivityWorker(this);
    m_connectivityThread = worker;
    connect(worker, &ConnectivityWorker::succeeded, this, [this] { setConnectivity(QStringLiteral("online")); });
    connect(worker, &ConnectivityWorker::failed, this, [this](const QString &error) { setConnectivity(QStringLiteral("offline"), error); });
    connect(worker, &QThread::finished, this, [this, worker] {
        if (m_connectivityThread == worker) m_connectivityThread = nullptr;
        worker->deleteLater();
    });
    worker->start();
}

void SetupController::setup()
{
    if (m_busy || m_folderSharingBusy || ready() || m_connectivityStatus != QLatin1String("online")) return;
    startOperation(false);
}

void SetupController::destroyContainer()
{
    if (m_busy || m_folderSharingBusy || (!ready() && m_progressTitle != QLatin1String("Destroy failed"))) return;
    m_destroying = true;
    emit stateChanged();
    startOperation(true);
}

void SetupController::startOperation(bool destroy)
{
    if (m_operationThread && m_operationThread->isRunning()) return;
    m_busy = true;
    m_progress = destroy ? tr("Destroying cubelinux Runtime…") : tr("Getting ready…");
    m_progressTitle = destroy ? tr("Destroying cubelinux Runtime") : tr("Getting ready");
    m_progressPercent = -1;
    emit progressChanged();
    emit stateChanged();
    auto *worker = new OperationWorker(destroy, this);
    m_operationThread = worker;
    connect(worker, &OperationWorker::progress, this, &SetupController::setProgress);
    connect(worker, &OperationWorker::succeeded, this, [this, destroy] { finishOperation(destroy, {}); });
    connect(worker, &OperationWorker::failed, this, [this, destroy](const QString &error) { finishOperation(destroy, error); });
    connect(worker, &QThread::finished, this, [this, worker] {
        if (m_operationThread == worker) m_operationThread = nullptr;
        worker->deleteLater();
    });
    worker->start();
}

void SetupController::finishOperation(bool destroy, const QString &error)
{
    m_busy = false;
    if (destroy) m_destroying = false;
    if (!error.isEmpty()) {
        m_progress = error;
        m_progressTitle = destroy ? tr("Destroy failed") : tr("Setup failed");
        m_progressPercent = -1;
    } else if (destroy) {
        m_progress.clear();
        m_progressTitle = tr("Environment destroyed");
        m_progressPercent = -1;
    } else {
        m_progress = tr("Linux Subsystem is ready.");
        m_progressTitle = tr("Setup complete");
        m_progressPercent = 100;
    }
    emit progressChanged();
    emit stateChanged();
    refreshStatus();
    try { m_sharedFolders = VShell::listSharedFolders(); emit sharedFoldersChanged(); } catch (...) { }
}

void SetupController::setProgress(const QString &message)
{
    m_progress = message;
    const QString title = titleForProgress(message);
    if (!title.isEmpty()) m_progressTitle = title;
    m_progressPercent = -1;
    emit progressChanged();
}

void SetupController::setConnectivity(const QString &status, const QString &error)
{
    if (m_connectivityStatus == status && m_connectivityError == error) return;
    m_connectivityStatus = status;
    m_connectivityError = error;
    emit connectivityChanged();
}

void SetupController::chooseSharedFolder()
{
    if (m_busy || m_folderSharingBusy || m_destroying || !ready()) return;
    const QString path = QFileDialog::getExistingDirectory(nullptr, tr("Choose a folder to share with Fedora"), QDir::homePath(), QFileDialog::ShowDirsOnly);
    if (!path.isEmpty()) addSharedFolder(path);
}

void SetupController::addSharedFolder(const QString &path) { startFolderOperation(QStringLiteral("add"), path); }
void SetupController::removeSharedFolder(const QString &id) { startFolderOperation(QStringLiteral("remove"), id); }

void SetupController::startFolderOperation(const QString &action, const QString &value)
{
    if (m_busy || m_folderSharingBusy || m_destroying || !ready() || (m_folderThread && m_folderThread->isRunning())) return;
    m_folderSharingBusy = true;
    m_folderSharingError = false;
    m_folderSharingMessage = tr("Updating Fedora folder access…");
    emit folderSharingChanged();
    auto *worker = new FolderWorker(action, value, this);
    m_folderThread = worker;
    connect(worker, &FolderWorker::progress, this, [this](const QString &message) {
        m_folderSharingMessage = message;
        emit folderSharingChanged();
    });
    connect(worker, &FolderWorker::succeeded, this, [this](const QVariantList &folders) { finishFolderOperation(folders, {}); });
    connect(worker, &FolderWorker::failed, this, [this](const QString &error) { finishFolderOperation({}, error); });
    connect(worker, &QThread::finished, this, [this, worker] {
        m_folderSharingBusy = false;
        if (m_folderThread == worker) m_folderThread = nullptr;
        emit folderSharingChanged();
        worker->deleteLater();
    });
    worker->start();
}

void SetupController::finishFolderOperation(const QVariantList &folders, const QString &error)
{
    m_folderSharingError = !error.isEmpty();
    m_folderSharingMessage = error;
    if (error.isEmpty()) {
        m_sharedFolders = folders;
        emit sharedFoldersChanged();
    }
    emit folderSharingChanged();
    refreshStatus();
}

void SetupController::setPortPublicAccess(int port, bool enabled)
{
    try {
        VShell::setPublicAccess(port, enabled);
        m_portForwardingMessage.clear();
        for (QVariant &item : m_forwardedPorts) {
            QVariantMap entry = item.toMap();
            if (entry.value(QStringLiteral("port")).toInt() == port) {
                entry.insert(QStringLiteral("publicAccess"), enabled);
                item = entry;
            }
        }
        emit forwardedPortsChanged();
    } catch (const std::exception &error) {
        m_portForwardingMessage = QString::fromUtf8(error.what());
    }
    emit portForwardingChanged();
}

void SetupController::refreshForwardedPorts()
{
    try {
        const QVariantList ports = VShell::listForwardedPorts();
        if (ports != m_forwardedPorts) {
            m_forwardedPorts = ports;
            emit forwardedPortsChanged();
        }
    } catch (...) { }
}

void SetupController::openShell()
{
    if (m_busy || m_folderSharingBusy || m_destroying) return;
    const QString program = VShell::isInitialized() ? QStringLiteral("konsole") : QStringLiteral("/usr/bin/cubelinux-vshell");
    const QStringList args = VShell::isInitialized() ? QStringList{QStringLiteral("--profile"), QStringLiteral("VShell")} : QStringList{};
    if (!QProcess::startDetached(program, args)) qWarning().noquote() << "Could not open" << program;
}

PreviewController::PreviewController(QObject *parent) : QObject(parent) {}

QString PreviewController::sharedHomePath() const { return QStringLiteral("/home/%1").arg(QDir::home().dirName()); }

QVariantList PreviewController::sharedFolders() const
{
    const QString path = QDir::home().filePath(QStringLiteral("Projects"));
    return {QVariantMap{{QStringLiteral("id"), QStringLiteral("preview-projects")},
                        {QStringLiteral("name"), QStringLiteral("Projects")},
                        {QStringLiteral("path"), path},
                        {QStringLiteral("mountPath"), QStringLiteral("/mnt/vshell-shares/projects")},
                        {QStringLiteral("available"), QStringLiteral("true")}}};
}

QVariantList PreviewController::forwardedPorts() const
{
    return {QVariantMap{{QStringLiteral("port"), 3000}, {QStringLiteral("status"), QStringLiteral("Forwarding")},
                        {QStringLiteral("hostAddress"), QStringLiteral("127.0.0.1:3000")},
                        {QStringLiteral("error"), QString()}, {QStringLiteral("publicAccess"), false}}};
}

void PreviewController::openShell() { emit previewActionRequested(tr("Open terminal")); }
void PreviewController::chooseSharedFolder() { emit previewActionRequested(tr("Add folder")); }
void PreviewController::removeSharedFolder(const QString &) { emit previewActionRequested(tr("Remove shared folder")); }
void PreviewController::setPortPublicAccess(int, bool) { emit previewActionRequested(tr("Change port exposure")); }

#include "setupcontroller.moc"
