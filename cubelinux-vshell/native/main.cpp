#include "setupcontroller.h"
#include "vshellbackend.h"

#include <QAbstractSocket>
#include <QApplication>
#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMessageBox>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTextStream>
#include <QTimer>
#include <QUrl>

#include <memory>
#include <chrono>
#include <thread>
#include <stdexcept>
#include <unistd.h>

namespace {
QString sessionServerName()
{
    return QStringLiteral("cubelinux-vshell-setup-%1").arg(static_cast<qulonglong>(::getuid()));
}

enum class ActivationResult { Activated, NoServer, Unresponsive };

ActivationResult requestExisting(const QByteArray &request, QByteArray *response = nullptr, int timeoutMs = 250)
{
    QLocalSocket socket;
    socket.connectToServer(sessionServerName());
    if (!socket.waitForConnected(timeoutMs)) return ActivationResult::NoServer;
    if (socket.write(request + '\n') != request.size() + 1 || !socket.waitForBytesWritten(1000))
        return ActivationResult::Unresponsive;
    if (!socket.waitForReadyRead(3000)) return ActivationResult::Unresponsive;
    const QByteArray line = socket.readLine().trimmed();
    if (response) *response = line;
    socket.disconnectFromServer();
    return line.isEmpty() ? ActivationResult::Unresponsive : ActivationResult::Activated;
}

bool claimSetupInstance(QLockFile &lock)
{
    if (lock.tryLock(0)) return true;
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (requestExisting(QByteArrayLiteral("show")) == ActivationResult::Activated) return false;
        if (lock.tryLock(0)) return true;
        if (lock.error() != QLockFile::LockFailedError)
            throw std::runtime_error("could not create the setup window lock");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

void handleSetupConnections(QLocalServer *server, SetupController *controller, QObject *window)
{
    while (server->hasPendingConnections()) {
        QLocalSocket *socket = server->nextPendingConnection();
        auto buffer = std::make_shared<QByteArray>();
        auto handled = std::make_shared<bool>(false);
        QObject::connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
        QObject::connect(socket, &QLocalSocket::readyRead, socket, [socket, buffer, handled, controller, window] {
            if (*handled) return;
            *buffer += socket->readAll();
            if (buffer->size() > 1024) {
                socket->write("error\n");
                socket->disconnectFromServer();
                *handled = true;
                return;
            }
            const qsizetype newline = buffer->indexOf('\n');
            if (newline < 0) return;
            *handled = true;
            const QByteArray command = buffer->left(newline).trimmed();
            QByteArray response;
            if (command == QByteArrayLiteral("show")) {
                window->setProperty("closeAfterSetup", false);
                QMetaObject::invokeMethod(window, "showNormal");
                QMetaObject::invokeMethod(window, "raise");
                QMetaObject::invokeMethod(window, "requestActivate");
                response = "shown\n";
            } else if (command == QByteArrayLiteral("activate-if-busy")) {
                if (controller->busy()) {
                    window->setProperty("closeAfterSetup", false);
                    QMetaObject::invokeMethod(window, "showNormal");
                    QMetaObject::invokeMethod(window, "raise");
                    QMetaObject::invokeMethod(window, "requestActivate");
                    response = "busy\n";
                } else response = "idle\n";
            } else response = "unknown\n";
            socket->write(response);
            socket->flush();
            socket->disconnectFromServer();
        });
        if (socket->bytesAvailable()) QMetaObject::invokeMethod(socket, "readyRead", Qt::DirectConnection);
    }
}

QString packageVersion(const QString &name)
{
    QProcess process;
    process.setProgram(QStringLiteral("rpm"));
    process.setArguments({QStringLiteral("-q"), QStringLiteral("--qf"), QStringLiteral("%{VERSION}-%{RELEASE}"), name});
    process.start();
    if (!process.waitForFinished(2000) || process.exitCode() != 0) return {};
    return QString::fromUtf8(process.readAllStandardOutput()).trimmed();
}

QString osReleaseValue(const QString &key)
{
    QFile file(QStringLiteral("/etc/os-release"));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return {};
    QTextStream stream(&file);
    while (!stream.atEnd()) {
        const QString line = stream.readLine();
        if (!line.startsWith(key + QLatin1Char('='))) continue;
        QString value = line.mid(key.size() + 1).trimmed();
        if (value.size() >= 2 && value.startsWith(QLatin1Char('"')) && value.endsWith(QLatin1Char('"')))
            value = value.mid(1, value.size() - 2);
        return value;
    }
    return {};
}

QString aboutComponentsJson()
{
    QJsonArray components;
    const auto add = [&components](const QString &name, const QString &description, const QString &version) {
        if (!version.isEmpty()) components.append(QJsonObject{{QStringLiteral("name"), name},
            {QStringLiteral("description"), description}, {QStringLiteral("version"), version}});
    };
    add(QStringLiteral("Qt"), QStringLiteral("Qt runtime"), QString::fromLatin1(qVersion()));
    add(QStringLiteral("KDE Frameworks (Kirigami)"), QStringLiteral("Installed Kirigami package"), packageVersion(QStringLiteral("kf6-kirigami")));
    add(QStringLiteral("KDE Plasma"), QStringLiteral("Installed Plasma workspace package"), packageVersion(QStringLiteral("plasma-workspace")));
    add(QStringLiteral("Operating system"), osReleaseValue(QStringLiteral("PRETTY_NAME")), osReleaseValue(QStringLiteral("VERSION_ID")));
    add(QStringLiteral("Kernel"), QStringLiteral("Linux kernel"), QSysInfo::kernelVersion());
    add(QStringLiteral("Architecture"), QStringLiteral("System architecture"), QSysInfo::currentCpuArchitecture());
    return QString::fromUtf8(QJsonDocument(components).toJson(QJsonDocument::Compact));
}

bool hasKirigami(QQmlApplicationEngine &engine)
{
    for (const QString &path : engine.importPathList())
        if (QFileInfo(QDir(path).filePath(QStringLiteral("org/kde/kirigami/qmldir"))).isFile()) return true;
    return false;
}

int runUi(int argc, char **argv, bool preview)
{
    if (!qEnvironmentVariableIsSet("QT_QUICK_CONTROLS_STYLE"))
        QQuickStyle::setStyle(QStringLiteral("org.kde.desktop"));
    if (preview && argc > 1) {
        argc = 1;
        argv[1] = nullptr;
    }
    QApplication app(argc, argv);
    app.setApplicationName(preview ? QStringLiteral("cubelinux-vshell-preview") : QStringLiteral("cubelinux-vshell"));
    app.setOrganizationName(QStringLiteral("cubelinux"));
    app.setQuitOnLastWindowClosed(preview);

    std::unique_ptr<QLockFile> lock;
    QLocalServer server;
    if (!preview) {
        QString runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
        if (runtime.isEmpty()) runtime = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
        if (runtime.isEmpty() || !QDir().mkpath(runtime)) {
            qCritical() << "cubelinux-vshell: desktop runtime directory is unavailable";
            return 1;
        }
        lock = std::make_unique<QLockFile>(QDir(runtime).filePath(sessionServerName() + QStringLiteral(".lock")));
        lock->setStaleLockTime(0);
        if (!claimSetupInstance(*lock)) return 0;
        QLocalServer::removeServer(sessionServerName());
        if (!server.listen(sessionServerName())) {
            qCritical().noquote() << "cubelinux-vshell: could not create setup window socket:" << server.errorString();
            return 1;
        }
    }

    QQmlApplicationEngine engine;
    QObject::connect(&engine, &QQmlApplicationEngine::warnings, &engine, [](const QList<QQmlError> &warnings) {
        for (const auto &warning : warnings) qWarning().noquote() << "QML:" << warning.toString();
    });
    QObject *controller = nullptr;
    QString qmlName = QStringLiteral("Main.qml");
    QString iconUrl;
    const QString qmlDirectory = preview ? QStringLiteral(CUBELINUX_VSHELL_BUILD_QML_DIR)
                                         : QStringLiteral(CUBELINUX_VSHELL_QML_DIR);
    if (preview) {
        if (!hasKirigami(engine)) {
            QMessageBox::critical(nullptr, QObject::tr("KDE Kirigami is required"),
                QObject::tr("The VShell preview uses the same Kirigami screens as the desktop app. Install KDE Kirigami and try again."));
            return 1;
        }
        auto *previewController = new PreviewController(&app);
        controller = previewController;
        engine.rootContext()->setContextProperty(QStringLiteral("previewController"), previewController);
        const QString icon = QDir(qmlDirectory).filePath(QStringLiteral("cubelinux-icon.png"));
        if (QFileInfo(icon).isFile()) iconUrl = QUrl::fromLocalFile(icon).toString();
        engine.rootContext()->setContextProperty(QStringLiteral("previewIconUrl"), iconUrl);
        qmlName = QStringLiteral("PreviewMain.qml");
    } else {
        auto *setupController = new SetupController(&app);
        controller = setupController;
        engine.rootContext()->setContextProperty(QStringLiteral("setupController"), setupController);
    }
    Q_UNUSED(controller);
    engine.rootContext()->setContextProperty(QStringLiteral("softwareVersion"), QStringLiteral(CUBELINUX_VSHELL_VERSION));
    engine.rootContext()->setContextProperty(QStringLiteral("aboutComponentsJson"), aboutComponentsJson());
    engine.load(QUrl::fromLocalFile(QDir(qmlDirectory).filePath(qmlName)));
    if (engine.rootObjects().isEmpty()) return 1;
    QObject *window = engine.rootObjects().constFirst();
    if (!preview) {
        auto *setupController = qobject_cast<SetupController *>(controller);
        QObject::connect(&server, &QLocalServer::newConnection, &server, [&server, setupController, window] {
            handleSetupConnections(&server, setupController, window);
        });
        handleSetupConnections(&server, setupController, window);
    }
    return app.exec();
}

int runCommand(const QStringList &arguments)
{
    if (arguments.isEmpty()) return -1;
    const QString command = arguments.constFirst();
    const VShell::Progress progress = [](const QString &message) { QTextStream(stdout) << message << Qt::endl; };
    try {
        if (command == QLatin1String("status")) { QTextStream(stdout) << VShell::status() << Qt::endl; return 0; }
        if (command == QLatin1String("init")) { VShell::initialize(progress); return 0; }
        if (command == QLatin1String("start")) { VShell::startRuntime(progress); return 0; }
        if (command == QLatin1String("enter")) return VShell::enter();
        if (command == QLatin1String("stop")) { VShell::stop(progress); return 0; }
        if (command == QLatin1String("watch-apps")) { VShell::watchApps(); return 0; }
        if (command == QLatin1String("launch-app")) {
            if (arguments.size() < 2) throw std::runtime_error("launch-app requires a Fedora desktop file path");
            return VShell::launchApp(arguments[1], arguments.mid(2));
        }
        if (command == QLatin1String("open-terminal")) {
            const bool initialized = VShell::isInitialized();
            const QString program = initialized ? QStringLiteral("konsole") : QStringLiteral("/usr/bin/cubelinux-vshell");
            const QStringList args = initialized ? QStringList{QStringLiteral("--profile"), QStringLiteral("VShell")} : QStringList{};
            if (!QProcess::startDetached(program, args)) throw std::runtime_error(QStringLiteral("Could not start %1.").arg(program).toUtf8().constData());
            return 0;
        }
        if (command == QLatin1String("activate-if-busy")) {
            QByteArray response;
            if (requestExisting(QByteArrayLiteral("activate-if-busy"), &response, 3000) != ActivationResult::Activated) return 1;
            return response == QByteArrayLiteral("busy") ? 0 : 1;
        }
    } catch (const std::exception &error) {
        QTextStream(stderr) << "cubelinux-vshell: " << QString::fromUtf8(error.what()) << Qt::endl;
        return 1;
    }
    QTextStream(stderr) << "Usage: cubelinux-vshell [init|start|enter|open-terminal|stop|status|activate-if-busy|watch-apps|launch-app PATH [FILE...]]" << Qt::endl;
    return 2;
}
}

int main(int argc, char **argv)
{
    const QString executable = QFileInfo(QString::fromLocal8Bit(argv[0])).fileName();
    QStringList arguments;
    for (int i = 1; i < argc; ++i) arguments.append(QString::fromLocal8Bit(argv[i]));
    try {
        if (executable == QLatin1String("cubelinux-vshell-host-setup")) {
            QCoreApplication app(argc, argv);
            app.setApplicationName(QStringLiteral("cubelinux-vshell-host-setup"));
            const bool userAddHook = arguments == QStringList{QStringLiteral("--useradd-post")};
            if (!arguments.isEmpty() && !userAddHook) throw std::runtime_error("This helper does not accept command-line arguments.");
            return VShell::runHostSetup(userAddHook);
        }
        if (executable == QLatin1String("cubelinux-vshell-launcher-sync")) {
            QCoreApplication app(argc, argv);
            app.setApplicationName(QStringLiteral("cubelinux-vshell-launcher-sync"));
            if (!arguments.isEmpty()) throw std::runtime_error("This helper does not accept command-line arguments.");
            return VShell::runLauncherSync();
        }
        if (!arguments.isEmpty() && arguments.constFirst() != QLatin1String("--preview")) {
            QCoreApplication app(argc, argv);
            app.setApplicationName(QStringLiteral("cubelinux-vshell"));
            app.setOrganizationName(QStringLiteral("cubelinux"));
            if (VShell::isInitialized()) {
                try { VShell::installRuntimeAutostart(); } catch (const std::exception &error) { qWarning() << error.what(); }
            }
            if (arguments.constFirst() != QLatin1String("watch-apps") && arguments.constFirst() != QLatin1String("launch-app")) {
                try { VShell::installShutdownHook(); } catch (const std::exception &error) { qWarning() << error.what(); }
            }
            return runCommand(arguments);
        }
        if (arguments.size() > 1) throw std::runtime_error("Unexpected command-line arguments.");
        const bool preview = !arguments.isEmpty();
        if (!preview) {
            if (VShell::isInitialized()) {
                try { VShell::installRuntimeAutostart(); } catch (const std::exception &error) { qWarning() << error.what(); }
            }
            try { VShell::installShutdownHook(); } catch (const std::exception &error) { qWarning() << error.what(); }
        }
        return runUi(argc, argv, preview);
    } catch (const std::exception &error) {
        QTextStream(stderr) << "cubelinux-vshell: " << QString::fromUtf8(error.what()) << Qt::endl;
        return 1;
    }
}
