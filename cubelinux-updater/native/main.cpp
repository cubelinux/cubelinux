#include "systeminfo.h"
#include "updatecontroller.h"
#include "updatertray.h"

#include <QAbstractSocket>
#include <QApplication>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QIcon>
#include <QLockFile>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMessageBox>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>

#include <memory>
#include <functional>
#include <unistd.h>

namespace {
enum class ActivationResult { Activated, NoServer, Unresponsive };

QString serverName()
{
    return QStringLiteral("cubelinux-updater-session-%1").arg(static_cast<qulonglong>(::getuid()));
}

ActivationResult activateExisting(bool showWindow)
{
    QLocalSocket socket;
    socket.connectToServer(serverName());
    if (!socket.waitForConnected(250)) return ActivationResult::NoServer;
    const QByteArray request = showWindow ? QByteArrayLiteral("show\n") : QByteArrayLiteral("background\n");
    if (socket.write(request) != request.size() || !socket.waitForBytesWritten(1000)) return ActivationResult::Unresponsive;
    if (!socket.waitForReadyRead(5000)) return ActivationResult::Unresponsive;
    if (socket.readAll().trimmed() != QByteArrayLiteral("ok")) return ActivationResult::Unresponsive;
    socket.disconnectFromServer();
    return ActivationResult::Activated;
}

QString previewState(const QStringList &arguments, bool *requested)
{
    *requested = false;
    for (const QString &argument : arguments) {
        if (argument == QLatin1String("--preview")) { *requested = true; return QStringLiteral("available"); }
        if (argument.startsWith(QStringLiteral("--preview="))) { *requested = true; return argument.mid(10).isEmpty() ? QStringLiteral("available") : argument.mid(10); }
    }
    return {};
}

bool isPreviewState(const QString &state)
{
    return QStringList{QStringLiteral("ready"), QStringLiteral("up-to-date"), QStringLiteral("available"),
            QStringLiteral("staged"), QStringLiteral("checking"), QStringLiteral("downloading"),
            QStringLiteral("preparing"), QStringLiteral("error")}.contains(state);
}

void connectActivationServer(QLocalServer *server, QObject *window, const std::function<void()> &showWindow)
{
    QObject::connect(server, &QLocalServer::newConnection, server, [server, window, showWindow] {
        while (QLocalSocket *connection = server->nextPendingConnection()) {
            QObject::connect(connection, &QLocalSocket::disconnected, connection, &QObject::deleteLater);
            auto requestBuffer = std::make_shared<QByteArray>();
            auto handled = std::make_shared<bool>(false);
            QObject::connect(connection, &QLocalSocket::readyRead, connection,
                [connection, window, showWindow, requestBuffer, handled] {
                    if (*handled) return;
                    *requestBuffer += connection->readAll();
                    const qsizetype newline = requestBuffer->indexOf('\n');
                    if (newline < 0) return;
                    *handled = true;
                    const QByteArray request = requestBuffer->left(newline);
                    if (request == QByteArrayLiteral("show")) showWindow();
                    else if (request != QByteArrayLiteral("background")) {
                        qWarning() << "Ignoring invalid updater activation request";
                        connection->write("error"); connection->disconnectFromServer(); return;
                    }
                    connection->write("ok\n"); connection->flush(); connection->disconnectFromServer();
                });
            if (connection->bytesAvailable()) QMetaObject::invokeMethod(connection, "readyRead", Qt::DirectConnection);
        }
    });
    Q_UNUSED(window);
}

int failToStart(const QString &details, bool background)
{
    qCritical().noquote() << "Updater could not start:" << details;
    if (!background) QMessageBox::critical(nullptr, QObject::tr("Updater could not start"),
        QObject::tr("%1\n\nCheck ~/.local/state/cubelinux-updater/cubelinux-updater.log for details.").arg(details));
    return 1;
}
}

int main(int argc, char **argv)
{
    QStringList arguments;
    for (int i = 0; i < argc; ++i) arguments << QString::fromLocal8Bit(argv[i]);
    bool preview = false;
    const QString sample = previewState(arguments.mid(1), &preview);
    if (preview && !isPreviewState(sample)) {
        qCritical().noquote() << "Unknown preview state" << sample;
        return 2;
    }

    bool background = arguments.contains(QStringLiteral("--background"));
    int qtArgumentCount = 0;
    for (int index = 0; index < argc; ++index) {
        const QString argument = QString::fromLocal8Bit(argv[index]);
        if (index > 0 && (argument == QLatin1String("--background") || argument == QLatin1String("--preview") || argument.startsWith(QStringLiteral("--preview=")))) continue;
        argv[qtArgumentCount++] = argv[index];
    }
    argv[qtArgumentCount] = nullptr;
    argc = qtArgumentCount;
    if (!qEnvironmentVariableIsSet("QT_QUICK_CONTROLS_STYLE")) QQuickStyle::setStyle(QStringLiteral("org.kde.desktop"));

    QApplication app(argc, argv);
    app.setApplicationName(preview ? QStringLiteral("cubelinux-updater-preview") : QStringLiteral("cubelinux-updater"));
    app.setOrganizationName(QStringLiteral("cubelinux"));
    app.setQuitOnLastWindowClosed(preview);
    configureUpdaterLogging();

    QLocalServer server;
    std::unique_ptr<QLockFile> startupLock;
    if (!preview) {
        const ActivationResult first = activateExisting(!background);
        if (first == ActivationResult::Activated) return 0;
        if (first == ActivationResult::Unresponsive) return failToStart(QObject::tr("An existing updater instance did not respond."), background);
        const QString runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
        if (runtime.isEmpty()) return failToStart(QObject::tr("The desktop session runtime directory is unavailable."), background);
        startupLock = std::make_unique<QLockFile>(QDir(runtime).filePath(serverName() + QStringLiteral(".startup.lock")));
        startupLock->setStaleLockTime(0);
        if (!startupLock->tryLock(5000)) {
            const ActivationResult retry = activateExisting(!background);
            if (retry == ActivationResult::Activated) return 0;
            return failToStart(QObject::tr("Another updater instance is starting or did not respond."), background);
        }
        const ActivationResult second = activateExisting(!background);
        if (second == ActivationResult::Activated) return 0;
        if (second == ActivationResult::Unresponsive) return failToStart(QObject::tr("An existing updater instance did not respond."), background);
        if (!server.listen(serverName())) {
            if (server.serverError() == QAbstractSocket::AddressInUseError && QLocalServer::removeServer(serverName()) && server.listen(serverName()))
                qWarning() << "Removed stale updater session socket and recovered";
            else {
                const QString error = server.errorString();
                return failToStart(QObject::tr("Another updater instance may be starting, or its session socket is unavailable.\n\n%1").arg(error), background);
            }
        }
        startupLock->unlock();
    }

    QQmlApplicationEngine engine;
    QObject::connect(&engine, &QQmlApplicationEngine::warnings, &engine, [](const QList<QQmlError> &warnings) {
        for (const auto &warning : warnings) qWarning().noquote() << "QML:" << warning.toString();
    });
    auto *controller = new UpdateController(preview, sample, &app);
    engine.rootContext()->setContextProperty(QStringLiteral("updateController"), controller);
    engine.rootContext()->setContextProperty(QStringLiteral("softwareVersion"), QStringLiteral(CUBELINUX_UPDATER_VERSION));
    engine.rootContext()->setContextProperty(QStringLiteral("aboutComponentsJson"), updaterAboutComponentsJson());
    engine.rootContext()->setContextProperty(QStringLiteral("previewMode"), preview);
    const QString qmlName = QStringLiteral("Main.qml");
    const QString qmlDirectory = preview ? QStringLiteral(CUBELINUX_UPDATER_BUILD_QML_DIR)
                                         : QStringLiteral(CUBELINUX_UPDATER_QML_DIR);
    const QString qmlPath = QDir(qmlDirectory).filePath(qmlName);
    engine.load(QUrl::fromLocalFile(qmlPath));
    if (engine.rootObjects().isEmpty()) return failToStart(QObject::tr("The updater interface failed to load."), background);
    QObject *window = engine.rootObjects().constFirst();
    const auto showWindow = [window] {
        QMetaObject::invokeMethod(window, "show");
        QMetaObject::invokeMethod(window, "raise");
        QMetaObject::invokeMethod(window, "requestActivate");
    };

    if (preview) showWindow();
    else {
        connectActivationServer(&server, window, showWindow);
        app.setWindowIcon(QIcon::fromTheme(QStringLiteral("system-software-update")));
        auto *tray = new UpdaterTray(controller, &app);
        tray->setShowWindowCallback(showWindow);
        if (!background) showWindow();
        controller->startAutomaticChecks();
    }
    QObject::connect(&app, &QCoreApplication::aboutToQuit, [] { qInfo() << "Updater is shutting down"; });
    return app.exec();
}
