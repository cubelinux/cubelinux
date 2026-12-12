#pragma once

#include <QJsonObject>
#include <QJsonValue>
#include <QObject>
#include <QPair>
#include <QProcess>
#include <QSettings>
#include <QStringList>
#include <QTimer>

class UpdateController final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString statusText READ statusText NOTIFY statusTextChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(bool updateAvailable READ updateAvailable NOTIFY updateAvailableChanged)
    Q_PROPERTY(bool updateStaged READ updateStaged NOTIFY updateStagedChanged)
    Q_PROPERTY(bool hasChecked READ hasChecked NOTIFY hasCheckedChanged)
    Q_PROPERTY(QString busyText READ busyText NOTIFY statusTextChanged)
    Q_PROPERTY(QString busyPhase READ busyPhase NOTIFY statusTextChanged)
    Q_PROPERTY(int progressPercent READ progressPercent NOTIFY progressChanged)
    Q_PROPERTY(QString downloadSize READ downloadSize NOTIFY progressChanged)
    Q_PROPERTY(QString latestVersion READ latestVersion NOTIFY imageDetailsChanged)
    Q_PROPERTY(QString latestUpdated READ latestUpdated NOTIFY imageDetailsChanged)
    Q_PROPERTY(QString installedVersion READ installedVersion NOTIFY imageDetailsChanged)
    Q_PROPERTY(QString errorDetails READ errorDetails NOTIFY errorDetailsChanged)

public:
    explicit UpdateController(bool preview = false, QString previewState = {}, QObject *parent = nullptr);

    QString statusText() const { return m_statusText; }
    bool busy() const { return m_busy; }
    bool updateAvailable() const { return m_updateAvailable; }
    bool updateStaged() const { return m_updateStaged; }
    bool hasChecked() const { return m_hasChecked; }
    QString busyText() const;
    QString busyPhase() const;
    int progressPercent() const { return m_progressPercent; }
    QString downloadSize() const;
    QString latestVersion() const { return m_latestVersion; }
    QString latestUpdated() const { return m_latestUpdated; }
    QString installedVersion() const { return m_installedVersion; }
    QString errorDetails() const { return m_errorDetails; }
    QString trayState() const { return m_trayState; }

    void startAutomaticChecks();
    void setPreviewState(const QString &state);

signals:
    void statusTextChanged();
    void busyChanged();
    void updateAvailableChanged();
    void updateStagedChanged();
    void hasCheckedChanged();
    void progressChanged();
    void imageDetailsChanged();
    void errorDetailsChanged();
    void trayStateChanged(const QString &state);
    void notificationRequested(const QString &summary, const QString &body,
                               const QString &kind, int timeout);

public slots:
    void checkForUpdates();
    void stageUpdate();
    void applyAndReboot();

private slots:
    void startAutomaticCheck();
    void readStdout();
    void readStderr();
    void processFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void processError(QProcess::ProcessError error);
    void tryAutomaticDownload();

private:
    bool startCommand(const QString &operation, const QStringList &arguments,
                      const QString &message, bool automatic = false);
    void setStatusText(const QString &value);
    void setBusy(bool value);
    void setUpdateAvailable(bool value);
    void setUpdateStaged(bool value);
    void setHasChecked(bool value);
    void setProgress(int percent, const QString &phase = QStringLiteral("download"));
    void setDownloadProgress(qint64 downloaded, qint64 total);
    void setImageDetails(const QString &version, const QString &updated);
    void setInstalledVersion(const QString &version);
    void setErrorDetails(const QString &value);
    void setTrayState(const QString &value);
    bool readProgressEvent(const QString &line);
    bool hasUnmeteredConnection() const;
    void completeCheck(bool succeeded, bool automatic);
    void notifyOncePerDay(const QString &summary, const QString &body,
                          const QString &kind, int timeout);
    QPair<QString, QString> statusImageDetails(const QByteArray &output, bool staged = false) const;
    QPair<QString, QString> formatImageDetails(const QJsonValue &version,
                                                const QJsonValue &timestamp = {}) const;
    static QString formatSize(qint64 size);

    bool m_preview = false;
    bool m_busy = false;
    bool m_updateAvailable = false;
    bool m_updateStaged = false;
    bool m_hasChecked = false;
    bool m_automaticOperation = false;
    QString m_operation;
    QString m_statusText = QStringLiteral("Check for updates to see if one is available.");
    QString m_processOutput;
    QString m_stderrOutput;
    QString m_stdoutDiagnostics;
    QString m_progressBuffer;
    QString m_errorDetails;
    QString m_progressPhase = QStringLiteral("download");
    QString m_latestVersion;
    QString m_latestUpdated;
    QString m_installedVersion;
    QString m_trayState = QStringLiteral("idle");
    int m_progressPercent = -1;
    qint64 m_downloadBytes = 0;
    qint64 m_downloadBytesTotal = 0;
    QSettings m_settings;
    QProcess m_process;
    QTimer m_autoCheckTimer;
    QTimer m_autoDownloadTimer;
};
