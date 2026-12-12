#pragma once

#include <QObject>
#include <QVariantList>

class QThread;
class QTimer;

class SetupController final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString progress READ progress NOTIFY progressChanged)
    Q_PROPERTY(QString progressTitle READ progressTitle NOTIFY progressChanged)
    Q_PROPERTY(int progressPercent READ progressPercent NOTIFY progressChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY stateChanged)
    Q_PROPERTY(bool ready READ ready NOTIFY stateChanged)
    Q_PROPERTY(bool destroying READ destroying NOTIFY stateChanged)
    Q_PROPERTY(bool setupFailed READ setupFailed NOTIFY progressChanged)
    Q_PROPERTY(bool setupComplete READ setupComplete NOTIFY progressChanged)
    Q_PROPERTY(bool destroyFailed READ destroyFailed NOTIFY progressChanged)
    Q_PROPERTY(QString connectivityStatus READ connectivityStatus NOTIFY connectivityChanged)
    Q_PROPERTY(QString connectivityError READ connectivityError NOTIFY connectivityChanged)
    Q_PROPERTY(QString containerStatus READ containerStatus NOTIFY containerStatusChanged)
    Q_PROPERTY(QVariantList sharedFolders READ sharedFolders NOTIFY sharedFoldersChanged)
    Q_PROPERTY(QVariantList forwardedPorts READ forwardedPorts NOTIFY forwardedPortsChanged)
    Q_PROPERTY(QString sharedHomePath READ sharedHomePath CONSTANT)
    Q_PROPERTY(bool folderSharingBusy READ folderSharingBusy NOTIFY folderSharingChanged)
    Q_PROPERTY(QString folderSharingMessage READ folderSharingMessage NOTIFY folderSharingChanged)
    Q_PROPERTY(bool folderSharingError READ folderSharingError NOTIFY folderSharingChanged)
    Q_PROPERTY(QString portForwardingMessage READ portForwardingMessage NOTIFY portForwardingChanged)

public:
    explicit SetupController(QObject *parent = nullptr);
    ~SetupController() override;

    QString progress() const { return m_progress; }
    QString progressTitle() const { return m_progressTitle; }
    int progressPercent() const { return m_progressPercent; }
    bool busy() const { return m_busy; }
    bool ready() const;
    bool destroying() const { return m_destroying; }
    bool setupFailed() const { return m_progressTitle == QStringLiteral("Setup failed"); }
    bool setupComplete() const { return m_progressTitle == QStringLiteral("Setup complete"); }
    bool destroyFailed() const { return m_progressTitle == QStringLiteral("Destroy failed"); }
    QString connectivityStatus() const { return m_connectivityStatus; }
    QString connectivityError() const { return m_connectivityError; }
    QString containerStatus() const { return m_containerStatus; }
    QVariantList sharedFolders() const { return m_sharedFolders; }
    QVariantList forwardedPorts() const { return m_forwardedPorts; }
    QString sharedHomePath() const;
    bool folderSharingBusy() const { return m_folderSharingBusy; }
    QString folderSharingMessage() const { return m_folderSharingMessage; }
    bool folderSharingError() const { return m_folderSharingError; }
    QString portForwardingMessage() const { return m_portForwardingMessage; }

signals:
    void progressChanged();
    void stateChanged();
    void containerStatusChanged();
    void sharedFoldersChanged();
    void folderSharingChanged();
    void forwardedPortsChanged();
    void portForwardingChanged();
    void connectivityChanged();

public slots:
    void refreshStatus();
    void checkInternet();
    void setup();
    void destroyContainer();
    void chooseSharedFolder();
    void addSharedFolder(const QString &path);
    void removeSharedFolder(const QString &id);
    void setPortPublicAccess(int port, bool enabled);
    void openShell();

private slots:
    void refreshForwardedPorts();

private:
    void startOperation(bool destroy);
    void startFolderOperation(const QString &action, const QString &value);
    void setProgress(const QString &message);
    void finishOperation(bool destroy, const QString &error);
    void finishFolderOperation(const QVariantList &folders, const QString &error);
    void setConnectivity(const QString &status, const QString &error = {});

    QString m_progress;
    QString m_progressTitle;
    QString m_connectivityStatus = QStringLiteral("unknown");
    QString m_connectivityError;
    QString m_containerStatus = QStringLiteral("not-set-up");
    QString m_folderSharingMessage;
    QString m_portForwardingMessage;
    QVariantList m_sharedFolders;
    QVariantList m_forwardedPorts;
    int m_progressPercent = -1;
    bool m_busy = false;
    bool m_destroying = false;
    bool m_folderSharingBusy = false;
    bool m_folderSharingError = false;
    QThread *m_operationThread = nullptr;
    QThread *m_folderThread = nullptr;
    QThread *m_connectivityThread = nullptr;
    QTimer *m_portTimer = nullptr;
};

class PreviewController final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool busy READ busy CONSTANT)
    Q_PROPERTY(bool ready READ ready CONSTANT)
    Q_PROPERTY(bool destroying READ destroying CONSTANT)
    Q_PROPERTY(bool folderSharingBusy READ folderSharingBusy CONSTANT)
    Q_PROPERTY(bool folderSharingError READ folderSharingError CONSTANT)
    Q_PROPERTY(QString folderSharingMessage READ folderSharingMessage CONSTANT)
    Q_PROPERTY(QString portForwardingMessage READ portForwardingMessage CONSTANT)
    Q_PROPERTY(QString containerStatus READ containerStatus CONSTANT)
    Q_PROPERTY(QString progress READ progress CONSTANT)
    Q_PROPERTY(bool setupFailed READ setupFailed CONSTANT)
    Q_PROPERTY(bool destroyFailed READ destroyFailed CONSTANT)
    Q_PROPERTY(QString connectivityStatus READ connectivityStatus CONSTANT)
    Q_PROPERTY(QString connectivityError READ connectivityError CONSTANT)
    Q_PROPERTY(QString sharedHomePath READ sharedHomePath CONSTANT)
    Q_PROPERTY(QVariantList sharedFolders READ sharedFolders CONSTANT)
    Q_PROPERTY(QVariantList forwardedPorts READ forwardedPorts CONSTANT)

public:
    explicit PreviewController(QObject *parent = nullptr);
    bool busy() const { return false; }
    bool ready() const { return false; }
    bool destroying() const { return false; }
    bool folderSharingBusy() const { return false; }
    bool folderSharingError() const { return false; }
    QString folderSharingMessage() const { return {}; }
    QString portForwardingMessage() const { return {}; }
    QString containerStatus() const { return QStringLiteral("running"); }
    QString progress() const { return {}; }
    bool setupFailed() const { return false; }
    bool destroyFailed() const { return false; }
    QString connectivityStatus() const { return QStringLiteral("online"); }
    QString connectivityError() const { return {}; }
    QString sharedHomePath() const;
    QVariantList sharedFolders() const;
    QVariantList forwardedPorts() const;

signals:
    void previewActionRequested(const QString &action);

public slots:
    void checkInternet() {}
    void openShell();
    void chooseSharedFolder();
    void removeSharedFolder(const QString &id);
    void setPortPublicAccess(int port, bool enabled);
};
