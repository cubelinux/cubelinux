#pragma once

#include <QString>
#include <QStringList>
#include <QVariantList>

#include <functional>

namespace VShell {
using Progress = std::function<void(const QString &)>;

QString homePath();
QString lxcPath();
QString configPath();
QString rootfsPath();
bool isInitialized();
QString status();
void installShutdownHook();
void installRuntimeAutostart();
void removeRuntimeAutostart();
bool startRuntime(const Progress &progress = {});
void stop(const Progress &progress = {});
int enter();
void initialize(const Progress &progress = {});
void destroyContainer(const Progress &progress = {});
void addSharedFolder(const QString &path, const Progress &progress = {});
void removeSharedFolder(const QString &id, const Progress &progress = {});
QVariantList listSharedFolders();
QVariantList listForwardedPorts();
void setPublicAccess(int port, bool enabled);
void refreshForwarding();
void discoverApps();
void clearApps();
void watchApps();
int launchApp(const QString &desktopFile, const QStringList &files);
int runHostSetup(bool fromUserAddHook);
int runLauncherSync();
}
