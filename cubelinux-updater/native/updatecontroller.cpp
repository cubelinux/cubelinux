#include "updatecontroller.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTextStream>
#include <QUrl>

#include <utility>

namespace {
constexpr qint64 DaySeconds = 24 * 60 * 60;
constexpr qint64 RetrySeconds = 60 * 60;
constexpr int StartupDelayMs = 90'000;
constexpr int DownloadRetryMs = 30 * 60 * 1000;

QString processText(const QByteArray &bytes)
{
    return QString::fromUtf8(bytes).trimmed();
}

QString imageVersionDate(const QString &version)
{
    static const QRegularExpression versionPattern(QStringLiteral(R"(^([0-9]{4}-[0-9]{2}-[0-9]{2})\+[0-9a-f]{7,40}$)"));
    const auto match = versionPattern.match(version);
    return match.hasMatch() ? match.captured(1) : QString();
}
}

UpdateController::UpdateController(bool preview, QString previewState, QObject *parent)
    : QObject(parent), m_preview(preview)
{
    m_process.setProgram(QStringLiteral("/usr/bin/pkexec"));
    connect(&m_process, &QProcess::readyReadStandardOutput, this, &UpdateController::readStdout);
    connect(&m_process, &QProcess::readyReadStandardError, this, &UpdateController::readStderr);
    connect(&m_process, &QProcess::finished, this, &UpdateController::processFinished);
    connect(&m_process, &QProcess::errorOccurred, this, &UpdateController::processError);
    m_autoCheckTimer.setSingleShot(true);
    connect(&m_autoCheckTimer, &QTimer::timeout, this, &UpdateController::startAutomaticCheck);
    m_autoDownloadTimer.setSingleShot(true);
    m_autoDownloadTimer.setInterval(DownloadRetryMs);
    connect(&m_autoDownloadTimer, &QTimer::timeout, this, &UpdateController::tryAutomaticDownload);
    if (preview)
        setPreviewState(previewState);
}

QString UpdateController::busyText() const
{
    if (m_operation == QLatin1String("stage")) {
        if (m_progressPhase == QLatin1String("prepare")) return tr("Finishing update...");
        return m_progressPercent >= 0 ? tr("Downloading... %1%").arg(m_progressPercent)
                                     : tr("Downloading...");
    }
    if (m_operation == QLatin1String("check")) return tr("Checking...");
    if (m_operation == QLatin1String("apply")) return tr("Restarting...");
    return tr("Please wait...");
}

QString UpdateController::busyPhase() const
{
    if (m_operation == QLatin1String("check")) return QStringLiteral("check");
    if (m_operation == QLatin1String("stage"))
        return m_progressPhase == QLatin1String("prepare") ? QStringLiteral("prepare") : QStringLiteral("download");
    if (m_operation == QLatin1String("apply")) return QStringLiteral("apply");
    return {};
}

QString UpdateController::downloadSize() const { return formatSize(m_downloadBytesTotal); }

QString UpdateController::formatSize(qint64 size)
{
    if (size <= 0) return {};
    double value = static_cast<double>(size);
    const QStringList units{QStringLiteral("B"), QStringLiteral("KB"), QStringLiteral("MB"),
                            QStringLiteral("GB"), QStringLiteral("TB")};
    for (const QString &unit : units) {
        if (value < 1024 || unit == QLatin1String("TB"))
            return unit == QLatin1String("B") ? QStringLiteral("%1 B").arg(size)
                                                : QStringLiteral("%1 %2").arg(value, 0, 'f', 1).arg(unit);
        value /= 1024;
    }
    return {};
}

void UpdateController::setStatusText(const QString &value) { if (m_statusText != value) { m_statusText = value; emit statusTextChanged(); } }
void UpdateController::setBusy(bool value) { if (m_busy != value) { m_busy = value; emit busyChanged(); } }
void UpdateController::setUpdateAvailable(bool value) { if (m_updateAvailable != value) { m_updateAvailable = value; emit updateAvailableChanged(); } }
void UpdateController::setUpdateStaged(bool value) { if (m_updateStaged != value) { m_updateStaged = value; emit updateStagedChanged(); } }
void UpdateController::setHasChecked(bool value) { if (m_hasChecked != value) { m_hasChecked = value; emit hasCheckedChanged(); } }
void UpdateController::setProgress(int percent, const QString &phase)
{
    percent = qBound(-1, percent, 100);
    if (m_progressPercent == percent && m_progressPhase == phase) return;
    m_progressPercent = percent; m_progressPhase = phase; emit progressChanged(); emit statusTextChanged();
}
void UpdateController::setDownloadProgress(qint64 downloaded, qint64 total)
{
    downloaded = qMax<qint64>(0, downloaded); total = qMax<qint64>(0, total);
    if (m_downloadBytes == downloaded && m_downloadBytesTotal == total) return;
    m_downloadBytes = downloaded; m_downloadBytesTotal = total; emit progressChanged();
}
void UpdateController::setImageDetails(const QString &version, const QString &updated)
{
    if (m_latestVersion == version && m_latestUpdated == updated) return;
    m_latestVersion = version; m_latestUpdated = updated; emit imageDetailsChanged();
}
void UpdateController::setInstalledVersion(const QString &version)
{
    if (m_installedVersion == version) return;
    m_installedVersion = version; emit imageDetailsChanged();
}
void UpdateController::setErrorDetails(const QString &value)
{
    const QString clean = value.trimmed();
    if (m_errorDetails == clean) return;
    m_errorDetails = clean; emit errorDetailsChanged();
}
void UpdateController::setTrayState(const QString &value)
{
    if (m_trayState == value) return;
    m_trayState = value; emit trayStateChanged(value);
}

QPair<QString, QString> UpdateController::formatImageDetails(const QJsonValue &versionValue,
                                                               const QJsonValue &timestampValue) const
{
    const QString version = versionValue.toString().trimmed();
    if (!version.isEmpty()) {
        const QString date = imageVersionDate(version);
        if (!date.isEmpty()) return {version, date};
    }
    return {version, timestampValue.toString().left(10).trimmed()};
}

QPair<QString, QString> UpdateController::statusImageDetails(const QByteArray &output, bool staged) const
{
    QJsonParseError error{};
    const auto document = QJsonDocument::fromJson(output, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) return {};
    const auto status = document.object().value(QStringLiteral("status")).toObject();
    auto deployment = staged ? status.value(QStringLiteral("staged")).toObject() : QJsonObject{};
    if (deployment.isEmpty()) deployment = status.value(QStringLiteral("booted")).toObject();
    const auto image = deployment.value(QStringLiteral("image")).toObject();
    return formatImageDetails(image.value(QStringLiteral("version")), image.value(QStringLiteral("timestamp")));
}

void UpdateController::setPreviewState(const QString &state)
{
    m_operation.clear(); setBusy(false); setUpdateAvailable(false); setUpdateStaged(false); setHasChecked(false);
    setErrorDetails({}); setProgress(-1); setDownloadProgress(0, 0); setImageDetails({}, {}); setInstalledVersion({}); setTrayState(QStringLiteral("idle"));
    if (state == QLatin1String("ready")) setStatusText(tr("Check for updates to see if one is available."));
    else if (state == QLatin1String("up-to-date")) {
        setHasChecked(true); setImageDetails(QStringLiteral("2026-10-29+a5c583a"), QStringLiteral("2026-10-29"));
        setInstalledVersion(QStringLiteral("2026-10-29+a5c583a")); setStatusText(tr("No updates are available right now."));
    } else if (QStringList{QStringLiteral("available"), QStringLiteral("staged"), QStringLiteral("downloading"), QStringLiteral("preparing")}.contains(state)) {
        setHasChecked(true); setImageDetails(QStringLiteral("2026.10"), QStringLiteral("2026-10-29"));
        setInstalledVersion(QStringLiteral("2026-10-29+a5c583a")); setDownloadProgress(0, 1'200'000'000);
        if (state == QLatin1String("available")) { setUpdateAvailable(true); setStatusText(tr("A system update is available.")); }
        else if (state == QLatin1String("staged")) { setUpdateStaged(true); setStatusText(tr("Your update is ready to finish installing.")); }
        else {
            setUpdateAvailable(true); setBusy(true); m_operation = QStringLiteral("stage");
            if (state == QLatin1String("downloading")) { setDownloadProgress(684'000'000, 1'200'000'000); setProgress(57); setStatusText(tr("Downloading the update...")); }
            else { setDownloadProgress(1'200'000'000, 1'200'000'000); setProgress(-1, QStringLiteral("prepare")); setStatusText(tr("Preparing the update...")); }
        }
    } else if (state == QLatin1String("checking")) { setBusy(true); m_operation = QStringLiteral("check"); setStatusText(tr("Checking for updates...")); }
    else if (state == QLatin1String("error")) { setHasChecked(true); setErrorDetails(tr("Sample preview error details.")); setStatusText(tr("Couldn't check for updates. Try again.")); }
}

bool UpdateController::startCommand(const QString &operation, const QStringList &arguments,
                                    const QString &message, bool automatic)
{
    if (m_process.state() != QProcess::NotRunning) return false;
    qInfo().noquote() << "Starting update operation:" << operation;
    m_operation = operation; m_automaticOperation = automatic; m_processOutput.clear(); m_stderrOutput.clear();
    m_stdoutDiagnostics.clear(); m_progressBuffer.clear(); setErrorDetails({}); setProgress(-1);
    if (operation == QLatin1String("check") || operation == QLatin1String("stage")) setDownloadProgress(0, 0);
    setStatusText(message); setBusy(true); setTrayState(operation == QLatin1String("check") && automatic ? QStringLiteral("checking") : QStringLiteral("busy"));
    QStringList args{QStringLiteral("/usr/libexec/cubelinux-updater-helper")}; args += arguments;
    m_process.start(QStringLiteral("/usr/bin/pkexec"), args);
    return true;
}

void UpdateController::startAutomaticChecks()
{
    if (m_preview) return;
    if (qEnvironmentVariable("USER") == QLatin1String("plasma-setup") && !QFile::exists(QStringLiteral("/etc/plasma-setup-done"))) return;
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const qint64 lastSuccess = m_settings.value(QStringLiteral("automatic/last-success"), 0).toLongLong();
    const qint64 lastAttempt = m_settings.value(QStringLiteral("automatic/last-attempt"), 0).toLongLong();
    const int delay = lastAttempt > lastSuccess && now - lastAttempt < RetrySeconds
        ? static_cast<int>((RetrySeconds - (now - lastAttempt)) * 1000) : StartupDelayMs;
    m_autoCheckTimer.start(qMax(1000, delay));
    qInfo() << "Scheduled automatic update check in" << delay / 60000.0 << "minutes";
}

void UpdateController::startAutomaticCheck()
{
    if (busy()) { m_autoCheckTimer.start(15 * 60 * 1000); return; }
    m_settings.setValue(QStringLiteral("automatic/last-attempt"), QDateTime::currentSecsSinceEpoch());
    setTrayState(QStringLiteral("checking"));
    if (!startCommand(QStringLiteral("check"), {QStringLiteral("check")}, tr("Checking for updates in the background..."), true))
        m_autoCheckTimer.start(15 * 60 * 1000);
}

void UpdateController::completeCheck(bool succeeded, bool automatic)
{
    if (succeeded) {
        m_settings.setValue(QStringLiteral("automatic/last-success"), QDateTime::currentSecsSinceEpoch());
        m_settings.remove(QStringLiteral("automatic/last-attempt")); m_settings.sync(); m_autoCheckTimer.start(static_cast<int>(DaySeconds * 1000));
    } else if (automatic) {
        m_settings.setValue(QStringLiteral("automatic/last-attempt"), QDateTime::currentSecsSinceEpoch());
        m_settings.sync(); m_autoCheckTimer.start(static_cast<int>(RetrySeconds * 1000));
    }
}

void UpdateController::notifyOncePerDay(const QString &summary, const QString &body,
                                         const QString &kind, int timeout)
{
    const QString key = QStringLiteral("automatic/last-notification/%1").arg(kind);
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    if (now - m_settings.value(key, 0).toLongLong() < DaySeconds) return;
    m_settings.setValue(key, now); m_settings.sync(); emit notificationRequested(summary, body, kind, timeout);
}

bool UpdateController::hasUnmeteredConnection() const
{
    QProcess devices; devices.start(QStringLiteral("nmcli"), {QStringLiteral("-t"), QStringLiteral("-f"), QStringLiteral("DEVICE,TYPE,STATE"), QStringLiteral("device"), QStringLiteral("status")});
    if (!devices.waitForFinished(5000) || devices.exitCode() != 0) return false;
    QStringList names;
    const QStringList networkTypes{QStringLiteral("wifi"), QStringLiteral("ethernet"), QStringLiteral("gsm"), QStringLiteral("cdma"), QStringLiteral("wimax"), QStringLiteral("bluetooth")};
    for (const auto &line : QString::fromUtf8(devices.readAllStandardOutput()).split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
        const auto fields = line.split(QLatin1Char(':'));
        if (fields.size() >= 3 && networkTypes.contains(fields.at(1).trimmed().toLower()) && fields.at(2).trimmed().toLower().startsWith(QStringLiteral("connected"))) names << fields.at(0).trimmed();
    }
    if (names.isEmpty()) return false;
    for (const auto &name : names) {
        QProcess meter; meter.start(QStringLiteral("nmcli"), {QStringLiteral("-g"), QStringLiteral("GENERAL.METERED"), QStringLiteral("device"), QStringLiteral("show"), name});
        if (!meter.waitForFinished(5000) || meter.exitCode() != 0) return false;
        const QString value = QString::fromUtf8(meter.readAllStandardOutput()).trimmed().toLower();
        if (value != QLatin1String("no") && value != QLatin1String("guess-no")) return false;
    }
    return true;
}

void UpdateController::tryAutomaticDownload()
{
    if (!m_updateAvailable || busy()) return;
    if (!hasUnmeteredConnection()) {
        setStatusText(tr("An update is available. Automatic download is paused until an unmetered connection is available."));
        setTrayState(QStringLiteral("available")); m_autoDownloadTimer.start(); return;
    }
    m_autoDownloadTimer.stop();
    if (!startCommand(QStringLiteral("stage"), {QStringLiteral("download")}, tr("Downloading the update in the background..."), true))
        m_autoDownloadTimer.start(15 * 60 * 1000);
}

void UpdateController::checkForUpdates()
{
    if (m_preview) { setPreviewState(QStringLiteral("available")); return; }
    startCommand(QStringLiteral("check"), {QStringLiteral("check")}, tr("Checking for updates..."));
}
void UpdateController::stageUpdate()
{
    if (!m_updateAvailable) return;
    m_autoDownloadTimer.stop();
    if (m_preview) { setPreviewState(QStringLiteral("staged")); return; }
    startCommand(QStringLiteral("stage"), {QStringLiteral("download")}, tr("Downloading the update... You can keep using your PC."));
}
void UpdateController::applyAndReboot()
{
    if (!m_updateStaged) return;
    if (m_preview) { setPreviewState(QStringLiteral("up-to-date")); return; }
    startCommand(QStringLiteral("apply"), {QStringLiteral("apply")}, tr("Restarting to finish installing the update..."));
}

void UpdateController::readStdout()
{
    const QString chunk = QString::fromUtf8(m_process.readAllStandardOutput());
    if (chunk.isEmpty()) return;
    if (m_operation != QLatin1String("stage")) { m_processOutput += chunk; return; }
    m_progressBuffer += chunk;
    auto lines = m_progressBuffer.split(QLatin1Char('\n'));
    m_progressBuffer = lines.takeLast();
    for (const QString &line : lines) if (!readProgressEvent(line)) m_stdoutDiagnostics += line + QLatin1Char('\n');
}
void UpdateController::readStderr() { m_stderrOutput += QString::fromUtf8(m_process.readAllStandardError()); }

bool UpdateController::readProgressEvent(const QString &line)
{
    QJsonParseError error{}; const auto document = QJsonDocument::fromJson(line.toUtf8(), &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) return false;
    const auto event = document.object(); const auto task = event.value(QStringLiteral("task")).toString();
    if (task == QLatin1String("pulling")) {
        const qint64 total = event.value(QStringLiteral("bytesTotal")).toVariant().toLongLong();
        const qint64 downloaded = event.value(QStringLiteral("bytes")).toVariant().toLongLong();
        if (total > 0) { setDownloadProgress(downloaded, total); setProgress(static_cast<int>(downloaded * 100 / total)); }
        else setProgress(-1);
    } else if (task == QLatin1String("importing") || task == QLatin1String("staging")) setProgress(-1, QStringLiteral("prepare"));
    else return false;
    return true;
}

void UpdateController::processFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    readStdout(); readStderr();
    if (m_operation == QLatin1String("stage")) { if (!readProgressEvent(m_progressBuffer)) m_stdoutDiagnostics += m_progressBuffer; m_progressBuffer.clear(); }
    setBusy(false);
    const QString output = m_processOutput.trimmed(); const QString operation = std::exchange(m_operation, {});
    const bool automatic = std::exchange(m_automaticOperation, false);
    if (operation == QLatin1String("check")) setHasChecked(true);
    const QString marker = QStringLiteral("CUBELINUX_UPDATER_STATUS_JSON_BEGIN");
    const int markerAt = output.indexOf(marker);
    const QString checkOutput = markerAt < 0 ? output : output.left(markerAt);
    const QByteArray statusOutput = markerAt < 0 ? QByteArray{} : output.mid(markerAt + marker.size()).trimmed().toUtf8();
    const bool rebootStarted = operation == QLatin1String("apply") && exitStatus == QProcess::CrashExit
        && (output + QLatin1Char('\n') + m_stderrOutput).toLower().contains(QStringLiteral("staged deployment will now be applied on reboot"));
    if (rebootStarted) {
        m_operation = QStringLiteral("apply"); setBusy(true); setTrayState(QStringLiteral("rebooting"));
        setStatusText(tr("Your PC is restarting to finish installing the update.")); qInfo() << "bootc initiated the reboot"; return;
    }
    if (exitCode != 0) {
        setTrayState(operation == QLatin1String("check") && automatic ? QStringLiteral("idle") : QStringLiteral("error"));
        QString details = m_stderrOutput.trimmed(); if (details.isEmpty()) details = m_stdoutDiagnostics.trimmed(); if (details.isEmpty()) details = output;
        setErrorDetails(details.right(2000));
        const QMap<QString, QString> failures{{QStringLiteral("check"), tr("Couldn't check for updates. Try again.")}, {QStringLiteral("stage"), tr("Couldn't download the update. Try again.")}, {QStringLiteral("apply"), tr("Couldn't finish installing the update. Try again.")}};
        setStatusText(failures.value(operation, tr("Something went wrong. Try again.")));
        if (operation == QLatin1String("check")) completeCheck(false, automatic);
        else if (operation == QLatin1String("stage") && automatic) {
            m_autoDownloadTimer.start(6 * 60 * 60 * 1000);
            notifyOncePerDay(tr("Could not download the system update"), tr("Open Updater to review the error and try again."), QStringLiteral("download-error"), 10000);
        }
        qWarning().noquote() << "Update operation" << operation << "failed:" << details.right(2000); return;
    }
    if (operation == QLatin1String("check")) {
        if (checkOutput.contains(QStringLiteral("Update available for:"))) {
            const auto installed = statusImageDetails(statusOutput); setInstalledVersion(installed.first);
            static const QRegularExpression versionPattern(QStringLiteral(R"(^\s*Version:\s*(.+)$)"), QRegularExpression::MultilineOption);
            const auto versionMatch = versionPattern.match(checkOutput);
            if (versionMatch.hasMatch()) {
                const QString version = versionMatch.captured(1).trimmed();
                setImageDetails(version, imageVersionDate(version));
            } else setImageDetails({}, {});
            setUpdateAvailable(true); setUpdateStaged(false); setTrayState(QStringLiteral("available"));
            setStatusText(tr("A system update is available. Preparing its download...")); completeCheck(true, automatic);
            notifyOncePerDay(tr("System update available"), tr("An update is ready. Open Updater to review its status or download it."), QStringLiteral("available"), 10000);
            QTimer::singleShot(0, this, &UpdateController::tryAutomaticDownload);
        } else if (checkOutput.contains(QStringLiteral("Staged update present, not changed"))) {
            setInstalledVersion(statusImageDetails(statusOutput).first); const auto staged = statusImageDetails(statusOutput, true);
            setImageDetails(staged.first, staged.second); setUpdateAvailable(false); setUpdateStaged(true); setTrayState(QStringLiteral("staged"));
            setStatusText(tr("Your update is ready. Restart your PC to finish installing it.")); m_autoDownloadTimer.stop(); completeCheck(true, automatic);
            if (automatic) notifyOncePerDay(tr("System update ready"), tr("Restart your PC when convenient to finish installing the update."), QStringLiteral("staged"), 0);
        } else if (checkOutput.contains(QStringLiteral("No changes in:")) || checkOutput.contains(QStringLiteral("No update available."))) {
            const auto latest = statusImageDetails(statusOutput); setImageDetails(latest.first, latest.second); setInstalledVersion(latest.first);
            setUpdateAvailable(false); setUpdateStaged(false); setTrayState(QStringLiteral("idle")); setStatusText(tr("You're up to date."));
            m_autoDownloadTimer.stop(); completeCheck(true, automatic);
        } else {
            setTrayState(QStringLiteral("error")); QString details = m_stderrOutput.trimmed(); if (details.isEmpty()) details = m_stdoutDiagnostics.trimmed();
            if (details.isEmpty()) details = checkOutput.trimmed(); if (details.isEmpty()) details = tr("The updater returned an unrecognized status.");
            setErrorDetails(details.right(2000)); setStatusText(tr("Couldn't tell whether an update is available. Try again.")); completeCheck(false, automatic);
        }
    } else if (operation == QLatin1String("stage")) {
        setUpdateAvailable(false); setUpdateStaged(true); setTrayState(QStringLiteral("staged"));
        setStatusText(tr("Update downloaded. Restart your PC to finish installing it.")); m_autoDownloadTimer.stop();
        if (automatic) notifyOncePerDay(tr("System update ready"), tr("Restart your PC when convenient to finish installing the update."), QStringLiteral("staged"), 0);
    } else if (operation == QLatin1String("apply")) {
        m_operation = QStringLiteral("apply"); setBusy(true); setTrayState(QStringLiteral("rebooting"));
        setStatusText(tr("Your PC is restarting to finish installing the update."));
    }
}

void UpdateController::processError(QProcess::ProcessError error)
{
    if (error == QProcess::Crashed && m_operation == QLatin1String("apply")) return;
    if (error != QProcess::FailedToStart) return;
    const QString operation = std::exchange(m_operation, {}); const bool automatic = std::exchange(m_automaticOperation, false);
    if (operation == QLatin1String("check")) setHasChecked(true);
    setBusy(false); setTrayState(operation == QLatin1String("check") && automatic ? QStringLiteral("idle") : QStringLiteral("error"));
    setErrorDetails(m_process.errorString()); setStatusText(tr("Couldn't start the update. Check that the password prompt is available."));
    if (operation == QLatin1String("check")) completeCheck(false, automatic);
    else if (operation == QLatin1String("stage") && automatic) m_autoDownloadTimer.start(6 * 60 * 60 * 1000);
}
