#include "systeminfo.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QProcess>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTextStream>
#include <QtGlobal>

#include <cstdio>

namespace {
QFile logFile;
QMutex logMutex;
QString logPath;

QString packageVersion(const QString &package)
{
    QProcess rpm;
    rpm.start(QStringLiteral("rpm"), {QStringLiteral("-q"), QStringLiteral("--qf"), QStringLiteral("%{VERSION}-%{RELEASE}"), package});
    if (!rpm.waitForFinished(2000) || rpm.exitCode() != 0) return {};
    return QString::fromUtf8(rpm.readAllStandardOutput()).trimmed();
}

QString osReleaseValue(const QString &key)
{
    QFile file(QStringLiteral("/etc/os-release"));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return {};
    QTextStream in(&file);
    while (!in.atEnd()) {
        const QString line = in.readLine();
        const QString prefix = key + QLatin1Char('=');
        if (!line.startsWith(prefix)) continue;
        QString value = line.mid(prefix.size()).trimmed();
        if (value.size() >= 2 && ((value.front() == QLatin1Char('"') && value.back() == QLatin1Char('"')) ||
                                 (value.front() == QLatin1Char('\'') && value.back() == QLatin1Char('\''))))
            value = value.mid(1, value.size() - 2);
        return value;
    }
    return {};
}

void rotateLog()
{
    if (!logFile.isOpen() || logFile.size() < 1024 * 1024) return;
    logFile.close();
    QFile::remove(logPath + QStringLiteral(".3"));
    QFile::rename(logPath + QStringLiteral(".2"), logPath + QStringLiteral(".3"));
    QFile::rename(logPath + QStringLiteral(".1"), logPath + QStringLiteral(".2"));
    QFile::rename(logPath, logPath + QStringLiteral(".1"));
    logFile.setFileName(logPath);
    logFile.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text);
}

void messageHandler(QtMsgType type, const QMessageLogContext &, const QString &message)
{
    QMutexLocker locker(&logMutex);
    const char *level = type == QtDebugMsg ? "DEBUG" : type == QtInfoMsg ? "INFO" :
                        type == QtWarningMsg ? "WARNING" : type == QtCriticalMsg ? "ERROR" : "CRITICAL";
    const QByteArray line = QStringLiteral("%1 %2 %3\n").arg(QDateTime::currentDateTime().toString(Qt::ISODate),
                            QString::fromLatin1(level), message).toUtf8();
    if (logFile.isOpen()) {
        rotateLog();
        logFile.write(line);
        logFile.flush();
    } else {
        fwrite(line.constData(), 1, static_cast<size_t>(line.size()), stderr);
    }
}
}

void configureUpdaterLogging()
{
    const QString directory = QStandardPaths::writableLocation(QStandardPaths::StateLocation);
    QDir().mkpath(directory);
    logPath = QDir(directory).filePath(QStringLiteral("cubelinux-updater.log"));
    logFile.setFileName(logPath);
    logFile.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text);
    qInstallMessageHandler(messageHandler);
    qInfo().noquote() << "Starting cubelinux-updater" << QCoreApplication::arguments().mid(1).join(QLatin1Char(' '));
}

QString updaterAboutComponentsJson()
{
    QJsonArray components;
    auto add = [&components](const QString &name, const QString &description, const QString &version) {
        if (version.isEmpty()) return;
        components.append(QJsonObject{{QStringLiteral("name"), name},
                                      {QStringLiteral("description"), description},
                                      {QStringLiteral("version"), version}});
    };
    add(QStringLiteral("Qt (runtime)"), QStringLiteral("Qt library version in use"), qVersion());
    add(QStringLiteral("KDE Frameworks (Kirigami)"), QStringLiteral("Installed Kirigami package"), packageVersion(QStringLiteral("kf6-kirigami")));
    add(QStringLiteral("KDE Frameworks (StatusNotifierItem)"), QStringLiteral("Installed tray integration"), packageVersion(QStringLiteral("kf6-kstatusnotifieritem")));
    add(QStringLiteral("KDE Plasma"), QStringLiteral("Installed Plasma workspace package"), packageVersion(QStringLiteral("plasma-workspace")));
    add(QStringLiteral("Operating system"), osReleaseValue(QStringLiteral("PRETTY_NAME")), osReleaseValue(QStringLiteral("VERSION_ID")));
    add(QStringLiteral("Kernel"), QStringLiteral("Linux kernel"), QSysInfo::kernelVersion());
    add(QStringLiteral("Architecture"), QStringLiteral("System architecture"), QSysInfo::currentCpuArchitecture());
    return QString::fromUtf8(QJsonDocument(components).toJson(QJsonDocument::Compact));
}
