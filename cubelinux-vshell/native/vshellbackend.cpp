#include "vshellbackend.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QMap>
#include <QSet>
#include <QLockFile>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QTextStream>
#include <QThread>
#include <QUrl>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <chrono>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>

namespace VShell {
namespace {
constexpr int GuestId = 50000;
constexpr int IdCount = 65536;
constexpr int MinSubId = 100000;
constexpr int MaxSubId = 600100000;
constexpr int MinimumForwardPort = 1024;
constexpr int GuestTcpPort = 10'002;
constexpr int GuestNetworkAddress = 0x0A000264; // 10.0.2.100
constexpr auto RuntimeImage = "docker://ghcr.io/cubelinux/cubelinux-vshell-runtime:main";
constexpr auto RuntimeMount = "/mnt/vshell-host-runtime";
constexpr auto X11Mount = "/mnt/vshell-host-x11";
constexpr auto HostSocketMarker = "# VShell host desktop sockets";
constexpr auto GpuStartMarker = "# VShell managed Intel and AMD GPU devices";
constexpr auto GpuEndMarker = "# End VShell managed Intel and AMD GPU devices";
constexpr auto SharedSection = "# VShell additional shared folders";
constexpr auto LauncherMarker = "X-CubeLinux-VShell-HostLauncher=true";
constexpr auto LauncherPrefix = "org.cubelinux.VShell.Fedora";
constexpr auto SlirpUnit = "cubelinux-vshell-slirp4netns.service";
constexpr auto SlirpGuestIpv4 = "10.0.2.100";

struct Account {
    uid_t uid{};
    gid_t gid{};
    QString name;
    QString home;
};
struct SubIdRange { qint64 start = 0; qint64 count = 0; };
struct DrmNode { QString path; unsigned int major = 0; unsigned int minor = 0; };

[[noreturn]] void fail(const QString &message)
{
    throw std::runtime_error(message.toUtf8().constData());
}

Account accountForUid(uid_t uid)
{
    const passwd *entry = ::getpwuid(uid);
    if (!entry) fail(QObject::tr("Could not find the desktop user account."));
    Account account{entry->pw_uid, entry->pw_gid, QString::fromLocal8Bit(entry->pw_name), QString::fromLocal8Bit(entry->pw_dir)};
    static const QRegularExpression validName(QStringLiteral("^[a-z_][a-z0-9_-]*$"));
    if (!validName.match(account.name).hasMatch()) fail(QObject::tr("Your account name contains characters VShell cannot use in Fedora."));
    if (account.uid == 0) fail(QObject::tr("Run Virtual Shell from your normal desktop account, not as root."));
    if (account.home.isEmpty() || !QFileInfo(account.home).isDir()) fail(QObject::tr("Your home folder could not be found."));
    if (account.home.contains(QRegularExpression(QStringLiteral("\\s")))) fail(QObject::tr("Your home folder path contains spaces, which LXC cannot bind safely yet."));
    return account;
}

Account currentAccount() { return accountForUid(::getuid()); }
QString dataHome() { return qEnvironmentVariable("XDG_DATA_HOME", QDir::home().filePath(QStringLiteral(".local/share"))); }
QString configHome() { return qEnvironmentVariable("XDG_CONFIG_HOME", QDir::home().filePath(QStringLiteral(".config"))); }
QString runtimeHome(const Account &account)
{
    const QString value = qEnvironmentVariable("XDG_RUNTIME_DIR", QStringLiteral("/run/user/%1").arg(account.uid));
    const QFileInfo info(value);
    if (!QDir::isAbsolutePath(value) || !info.isDir() || info.ownerId() != account.uid) return {};
    return info.absoluteFilePath();
}

struct CommandResult { int code = -1; QString output; };
CommandResult runCommand(const QString &program, const QStringList &arguments,
                         const Progress &progress = {}, int timeoutMs = -1,
                         const QProcessEnvironment &environment = {})
{
    QProcess process;
    process.setProgram(program);
    process.setArguments(arguments);
    process.setProcessChannelMode(QProcess::MergedChannels);
    if (!environment.isEmpty()) process.setProcessEnvironment(environment);
    process.start();
    if (!process.waitForStarted(10000)) return {-1, process.errorString()};
    QByteArray pending;
    QByteArray collected;
    QElapsedTimer timer; timer.start();
    while (process.state() != QProcess::NotRunning) {
        if (timeoutMs >= 0 && timer.elapsed() > timeoutMs) {
            process.kill(); process.waitForFinished(3000);
            return {-1, QObject::tr("Command timed out: %1").arg(program)};
        }
        process.waitForReadyRead(100);
        const QByteArray bytes = process.readAll();
        if (!bytes.isEmpty()) {
            collected += bytes;
            pending += bytes;
            if (progress) {
                while (true) {
                    const qsizetype newline = pending.indexOf('\n');
                    if (newline < 0) break;
                    const QString line = QString::fromUtf8(pending.left(newline)).trimmed();
                    pending.remove(0, newline + 1);
                    if (!line.isEmpty()) progress(line);
                }
            }
        }
    }
    const QByteArray remaining = process.readAll();
    collected += remaining;
    pending += remaining;
    if (progress && !pending.trimmed().isEmpty()) progress(QString::fromUtf8(pending).trimmed());
    return {process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -1, QString::fromUtf8(collected).trimmed()};
}

QString runChecked(const QString &program, const QStringList &arguments,
                   const Progress &progress = {}, int timeoutMs = -1,
                   const QProcessEnvironment &environment = {})
{
    const CommandResult result = runCommand(program, arguments, progress, timeoutMs, environment);
    if (result.code != 0) fail(result.output.isEmpty() ? QObject::tr("Command exited with status %1.").arg(result.code) : result.output.right(4000));
    return result.output;
}

QString findExecutable(const QString &name)
{
    const QString path = QStandardPaths::findExecutable(name);
    if (path.isEmpty()) fail(QObject::tr("%1 is not installed.").arg(name));
    return path;
}

void report(const Progress &progress, const QString &message) { if (progress) progress(message); }

QString escapeMountPath(QString path)
{
    path.replace(QStringLiteral("\\"), QStringLiteral("\\\\"));
    path.replace(QStringLiteral(" "), QStringLiteral("\\040"));
    return path;
}

void atomicWrite(const QString &path, const QByteArray &contents, QFile::Permissions permissions = {})
{
    QSaveFile output(path);
    if (!output.open(QIODevice::WriteOnly)) fail(QObject::tr("Could not write %1: %2").arg(path, output.errorString()));
    if (output.write(contents) != contents.size()) fail(QObject::tr("Could not write %1 completely.").arg(path));
    if (permissions != QFile::Permissions{}) output.setPermissions(permissions);
    if (!output.commit()) fail(QObject::tr("Could not save %1: %2").arg(path, output.errorString()));
}

QString rootlessScope(const QString &program, const QStringList &arguments)
{
    const QString systemdRun = findExecutable(QStringLiteral("systemd-run"));
    QStringList command{QStringLiteral("--user"), QStringLiteral("--scope"), QStringLiteral("--quiet"), QStringLiteral("--property=Delegate=yes"), QStringLiteral("--"), program};
    command += arguments;
    return runChecked(systemdRun, command);
}

bool containerRunning()
{
    const CommandResult result = runCommand(QStringLiteral("lxc-info"), {QStringLiteral("--name"), QStringLiteral("vshell"), QStringLiteral("--lxcpath"), lxcPath()}, {}, 5000);
    return result.code == 0 && result.output.contains(QStringLiteral("RUNNING"));
}

QByteArray readFile(const QString &path, const QByteArray &fallback = {})
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return fallback;
    return file.readAll();
}

QList<SubIdRange> readSubIdRanges(const QString &path, const Account &account)
{
    QList<SubIdRange> ranges;
    const auto lines = QString::fromUtf8(readFile(path)).split(QLatin1Char('\n'));
    for (const QString &line : lines) {
        const auto fields = line.split(QLatin1Char(':'));
        if (fields.size() != 3 || (fields[0] != account.name && fields[0] != QString::number(account.uid))) continue;
        bool startOk = false, countOk = false;
        const qint64 start = fields[1].toLongLong(&startOk), count = fields[2].toLongLong(&countOk);
        if (startOk && countOk && count >= IdCount) ranges.append({start, count});
    }
    return ranges;
}

std::optional<SubIdRange> userRange(const QString &path, const Account &account, quint64 id)
{
    for (const auto &range : readSubIdRanges(path, account))
        if (!(range.start <= static_cast<qint64>(id) && static_cast<qint64>(id) < range.start + range.count)) return range;
    return std::nullopt;
}

QPair<SubIdRange, SubIdRange> idRanges(const Account &account)
{
    const auto uidRange = userRange(QStringLiteral("/etc/subuid"), account, account.uid);
    const auto gidRange = userRange(QStringLiteral("/etc/subgid"), account, account.gid);
    if (!uidRange || !gidRange) fail(QObject::tr("Virtual Shell could not find a 65,536-ID range for your account. Run setup again and approve the one-time LXC permission request."));
    return {*uidRange, *gidRange};
}

qint64 freeSubIdRange(const QString &path, quint64 identityId)
{
    QList<QPair<qint64, qint64>> occupied;
    QFile file(path);
    if (file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QTextStream in(&file);
        while (!in.atEnd()) {
            const auto parts = in.readLine().split(QLatin1Char(':'));
            if (parts.size() != 3) continue;
            bool a = false, b = false; const qint64 start = parts[1].toLongLong(&a), count = parts[2].toLongLong(&b);
            if (a && b && count > 0) occupied.append({start, start + count});
        }
    }
    std::sort(occupied.begin(), occupied.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    qint64 candidate = MinSubId;
    for (const auto &range : occupied) {
        if (candidate + IdCount <= range.first && !(candidate <= static_cast<qint64>(identityId) && static_cast<qint64>(identityId) < candidate + IdCount)) return candidate;
        if (candidate < range.second) candidate = ((range.second + IdCount - 1) / IdCount) * IdCount;
    }
    if (candidate <= static_cast<qint64>(identityId) && static_cast<qint64>(identityId) < candidate + IdCount) candidate += IdCount;
    if (candidate + IdCount <= MaxSubId) return candidate;
    fail(QObject::tr("No free subordinate user/group ID range is available."));
}

void ensureHostIdRanges(const Account &account)
{
    auto uidRange = userRange(QStringLiteral("/etc/subuid"), account, account.uid);
    auto gidRange = userRange(QStringLiteral("/etc/subgid"), account, account.gid);
    QStringList args;
    if (!uidRange) { const auto start = freeSubIdRange(QStringLiteral("/etc/subuid"), account.uid); args << QStringLiteral("--add-subuids") << QStringLiteral("%1-%2").arg(start).arg(start + IdCount - 1); }
    if (!gidRange) { const auto start = freeSubIdRange(QStringLiteral("/etc/subgid"), account.gid); args << QStringLiteral("--add-subgids") << QStringLiteral("%1-%2").arg(start).arg(start + IdCount - 1); }
    if (!args.isEmpty()) { args << account.name; runChecked(QStringLiteral("/usr/sbin/usermod"), args); }
    idRanges(account);
}

QString runtimeSocketPath(const Account &account)
{
    const QString runtime = runtimeHome(account);
    if (runtime.isEmpty()) return {};
    return QDir(runtime).filePath(QStringLiteral("cubelinux-vshell-slirp4netns.sock"));
}

QString apiRequest(const QJsonObject &request, const Account &account, int timeoutMs = 2000)
{
    const QString socketPath = runtimeSocketPath(account);
    if (socketPath.isEmpty()) fail(QObject::tr("The desktop session runtime directory is unavailable."));
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) fail(QObject::tr("Could not connect to the slirp4netns API: %1").arg(QString::fromLocal8Bit(std::strerror(errno))));
    timeval timeout{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    sockaddr_un address{}; address.sun_family = AF_UNIX;
    const QByteArray localPath = QFile::encodeName(socketPath);
    if (localPath.size() >= static_cast<int>(sizeof(address.sun_path))) { ::close(fd); fail(QObject::tr("The slirp4netns API socket path is too long.")); }
    std::memcpy(address.sun_path, localPath.constData(), static_cast<size_t>(localPath.size() + 1));
    if (::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) { const QString error = QString::fromLocal8Bit(std::strerror(errno)); ::close(fd); fail(QObject::tr("Could not connect to slirp4netns: %1").arg(error)); }
    const QByteArray payload = QJsonDocument(request).toJson(QJsonDocument::Compact);
    if (::write(fd, payload.constData(), static_cast<size_t>(payload.size())) != payload.size()) { ::close(fd); fail(QObject::tr("Could not send a slirp4netns API request.")); }
    ::shutdown(fd, SHUT_WR);
    QByteArray response; char buffer[4096]; ssize_t read = 0;
    while ((read = ::recv(fd, buffer, sizeof(buffer), 0)) > 0) {
        response.append(buffer, static_cast<qsizetype>(read));
        if (response.size() > 65536) { ::close(fd); fail(QObject::tr("The slirp4netns API returned an oversized response.")); }
    }
    ::close(fd);
    QJsonParseError parse{}; const QJsonDocument document = QJsonDocument::fromJson(response, &parse);
    if (parse.error != QJsonParseError::NoError || !document.isObject()) fail(QObject::tr("The slirp4netns API returned an invalid response."));
    const QJsonObject object = document.object();
    if (object.contains(QStringLiteral("error"))) {
        QJsonValue detail = object.value(QStringLiteral("error"));
        if (detail.isObject()) detail = detail.toObject().value(QStringLiteral("desc"));
        fail(QObject::tr("slirp4netns rejected a port-forwarding request: %1").arg(detail.toVariant().toString()));
    }
    return QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Compact));
}

bool slirpActive()
{
    return runCommand(QStringLiteral("systemctl"), {QStringLiteral("--user"), QStringLiteral("is-active"), QStringLiteral("--quiet"), QString::fromLatin1(SlirpUnit)}, {}, 5000).code == 0;
}

void stopSlirp(const Account &account)
{
    const auto result = runCommand(QStringLiteral("systemctl"), {QStringLiteral("--user"), QStringLiteral("stop"), QString::fromLatin1(SlirpUnit)}, {}, 20000);
    if (result.code && slirpActive()) fail(result.output.isEmpty() ? QObject::tr("systemd could not stop slirp4netns.") : result.output);
    runCommand(QStringLiteral("systemctl"), {QStringLiteral("--user"), QStringLiteral("reset-failed"), QString::fromLatin1(SlirpUnit)});
    const QString runtime = runtimeHome(account);
    if (!runtime.isEmpty()) {
        QFile::remove(QDir(runtime).filePath(QStringLiteral("cubelinux-vshell-slirp4netns.sock")));
        QFile::remove(QDir(runtime).filePath(QStringLiteral("cubelinux-vshell-slirp4netns.pid")));
    }
}

bool slirpReady(const Account &account)
{
    if (!slirpActive() || !QFileInfo::exists(runtimeSocketPath(account))) return false;
    try {
        const auto result = QJsonDocument::fromJson(apiRequest(QJsonObject{{QStringLiteral("execute"), QStringLiteral("list_hostfwd")}}, account, 1000).toUtf8()).object();
        QJsonObject response = result.value(QStringLiteral("return")).toObject(); if (response.isEmpty()) response = result;
        return response.value(QStringLiteral("entries")).isArray();
    } catch (...) { return false; }
}

void ensureSlirpRunning(pid_t containerPid, const Account &account)
{
    if (containerPid <= 1) fail(QObject::tr("LXC did not provide a valid container process ID."));
    const QString runtime = runtimeHome(account);
    if (runtime.isEmpty()) fail(QObject::tr("The desktop session runtime directory is unavailable."));
    const QString lockPath = QDir(runtime).filePath(QStringLiteral("cubelinux-vshell-slirp4netns.lock"));
    QLockFile lock(lockPath); lock.setStaleLockTime(0);
    if (!lock.tryLock(10000)) fail(QObject::tr("Could not lock the user-mode network setup."));
    const QString pidPath = QDir(runtime).filePath(QStringLiteral("cubelinux-vshell-slirp4netns.pid"));
    bool ok = false; const qint64 activePid = QString::fromUtf8(readFile(pidPath)).trimmed().toLongLong(&ok);
    if (ok && activePid == containerPid && slirpReady(account)) return;
    if (slirpActive()) stopSlirp(account);
    else { QFile::remove(runtimeSocketPath(account)); QFile::remove(pidPath); }
    const QString slirp = findExecutable(QStringLiteral("slirp4netns"));
    runChecked(QStringLiteral("systemctl"), {QStringLiteral("--user"), QStringLiteral("reset-failed"), QString::fromLatin1(SlirpUnit)});
    const QString unitArg = QStringLiteral("--unit=%1").arg(QString::fromLatin1(SlirpUnit));
    runChecked(QStringLiteral("systemd-run"), {QStringLiteral("--user"), QStringLiteral("--unit=%1").arg(QString::fromLatin1(SlirpUnit)), QStringLiteral("--collect"), QStringLiteral("--property=Delegate=yes"), QStringLiteral("--property=KillMode=control-group"), QStringLiteral("--"), slirp, QStringLiteral("--configure"), QStringLiteral("--disable-host-loopback"), QStringLiteral("--api-socket=%1").arg(runtimeSocketPath(account)), QString::number(containerPid), QStringLiteral("tap0")}, {}, 20000);
    Q_UNUSED(unitArg);
    atomicWrite(pidPath, QByteArray::number(containerPid) + '\n', QFile::ReadOwner | QFile::WriteOwner);
    QElapsedTimer timer; timer.start();
    while (timer.elapsed() < 10000) { if (slirpReady(account)) return; std::this_thread::sleep_for(std::chrono::milliseconds(100)); }
    const QString journal = runCommand(QStringLiteral("journalctl"), {QStringLiteral("--user"), QStringLiteral("-u"), QString::fromLatin1(SlirpUnit), QStringLiteral("-n"), QStringLiteral("20"), QStringLiteral("--no-pager")}, {}, 5000).output;
    stopSlirp(account);
    fail(QObject::tr("slirp4netns did not become ready: %1").arg(journal.right(2000).isEmpty() ? QStringLiteral("The API socket did not become ready.") : journal.right(2000)));
}

QStringList readLines(const QString &path)
{
    return QString::fromUtf8(readFile(path)).split(QLatin1Char('\n'), Qt::KeepEmptyParts);
}

void writeConfig(const QStringList &lines)
{
    const QString path = configPath();
    const QFile::Permissions permissions = QFileInfo(path).permissions();
    QByteArray text = lines.join(QLatin1Char('\n')).trimmed().toUtf8() + '\n';
    atomicWrite(path, text, permissions);
}

bool ensureSlirpConfig()
{
    const QString path = configPath(); if (!QFileInfo(path).isFile()) return false;
    const QStringList original = readLines(path); QStringList lines = original;
    QStringList network;
    for (const auto &line : lines) if (line.startsWith(QStringLiteral("lxc.net."))) network << line;
    if (network != QStringList{QStringLiteral("lxc.net.0.type = empty")}) {
        lines.erase(std::remove_if(lines.begin(), lines.end(), [](const QString &line) { return line.startsWith(QStringLiteral("lxc.net.")); }), lines.end());
        const int insertAt = !lines.isEmpty() && lines.first().startsWith(QStringLiteral("lxc.include")) ? 1 : 0;
        lines.insert(insertAt, QStringLiteral("lxc.net.0.type = empty"));
    }
    for (QString &line : lines) {
        if (!line.startsWith(QStringLiteral("lxc.mount.auto"))) continue;
        const QString key = line.section(QLatin1Char('='), 0, 0).trimmed();
        QString value = line.section(QLatin1Char('='), 1).trimmed();
        value.replace(QStringLiteral("proc:rw"), QStringLiteral("proc:mixed"));
        line = key + QStringLiteral(" = ") + value;
    }
    lines.erase(std::remove_if(lines.begin(), lines.end(), [](const QString &line) {
        return line.contains(QStringLiteral("lxc.mount.entry = proc var/lib/cubelinux-vshell/proc proc "));
    }), lines.end());
    auto ensureMarked = [&lines](const QString &marker, const QString &entry, bool prefixMatch) {
        const int markerIndex = lines.indexOf(marker);
        if (markerIndex >= 0 && markerIndex + 1 < lines.size() && lines[markerIndex + 1].trimmed() == entry) return;
        if (markerIndex >= 0) {
            lines.removeAt(markerIndex);
            if (markerIndex < lines.size() && (prefixMatch ? lines[markerIndex].trimmed().startsWith(entry) : lines[markerIndex].trimmed() == entry)) lines.removeAt(markerIndex);
        }
        const bool exists = std::any_of(lines.cbegin(), lines.cend(), [&entry, prefixMatch](const QString &line) {
            const QString text = line.trimmed(); return prefixMatch ? text.startsWith(entry) : text == entry;
        });
        if (!exists) { lines << marker << entry; }
    };
    ensureMarked(QStringLiteral("# VShell Flatpak nested proc mount"), QStringLiteral("lxc.mount.entry = proc proc2 proc nosuid,nodev,noexec,relatime,create=dir 0 0"), false);
    ensureMarked(QStringLiteral("# VShell Flatpak user namespace sysctl mount"), QStringLiteral("lxc.mount.entry = proc2/sys/user proc/sys/user none bind,relative,rw 0 0"), true);
    if (lines == original) return false;
    writeConfig(lines); return true;
}

QList<DrmNode> accessibleDrmDevices()
{
    QList<DrmNode> result;
    QDir deviceDir(QStringLiteral("/dev/dri")); QDir sysfs(QStringLiteral("/sys/class/drm"));
    if (!deviceDir.exists() || !sysfs.exists()) return result;
    const auto names = deviceDir.entryList(QDir::System | QDir::NoDotAndDotDot, QDir::Name);
    static const QRegularExpression allowed(QStringLiteral("^(?:card[0-9]+|renderD[0-9]+)$"));
    for (const auto &name : names) {
        if (!allowed.match(name).hasMatch()) continue;
        const QString path = deviceDir.filePath(name);
        const QString vendor = QString::fromLatin1(readFile(sysfs.filePath(name + QStringLiteral("/device/vendor")))).trimmed().toLower();
        if (vendor != QLatin1String("0x8086") && vendor != QLatin1String("0x1002")) continue;
        struct stat metadata{}; const QByteArray encoded = QFile::encodeName(path);
        if (::stat(encoded.constData(), &metadata) != 0 || !S_ISCHR(metadata.st_mode) || ::access(encoded.constData(), R_OK | W_OK) != 0) continue;
        result.append({path, major(metadata.st_rdev), minor(metadata.st_rdev)});
    }
    return result;
}

bool ensureGpuMounts()
{
    if (!QFileInfo(configPath()).isFile()) return false;
    const QString original = QString::fromUtf8(readFile(configPath()));
    QStringList lines = original.split(QLatin1Char('\n'));
    QStringList kept; int insertion = -1; bool skipping = false;
    for (const QString &line : lines) {
        if (line == QLatin1String(GpuStartMarker)) { if (insertion < 0) insertion = kept.size(); skipping = true; continue; }
        if (skipping) { if (line == QLatin1String(GpuEndMarker)) skipping = false; continue; }
        if (line == QLatin1String(GpuEndMarker)) continue;
        kept << line;
    }
    QStringList section;
    const auto devices = accessibleDrmDevices();
    if (!devices.isEmpty()) {
        section << QString::fromLatin1(GpuStartMarker) << QStringLiteral("lxc.mount.entry = tmpfs dev/dri tmpfs nosuid,noexec,mode=0755,size=64k,nr_inodes=64,create=dir 0 0");
        for (const auto &device : devices) {
            const QString name = QFileInfo(device.path).fileName();
            section << QStringLiteral("lxc.mount.entry = %1 dev/dri/%2 none bind,create=file,optional 0 0").arg(escapeMountPath(device.path), name)
                    << QStringLiteral("lxc.cgroup2.devices.allow = c %1:%2 rw").arg(device.major).arg(device.minor);
        }
        section << QString::fromLatin1(GpuEndMarker);
    }
    if (!section.isEmpty()) { if (insertion < 0) insertion = kept.size(); for (int i = section.size() - 1; i >= 0; --i) kept.insert(insertion, section[i]); }
    const QString updated = kept.join(QLatin1Char('\n')).trimmed() + QLatin1Char('\n');
    if (updated == original) return false;
    writeConfig(kept); return true;
}

QString hostRuntimeValue(QString value, const QString &runtime)
{
    if (runtime.isEmpty()) return value;
    const QString escaped = QRegularExpression::escape(runtime);
    QRegularExpression pattern(QStringLiteral("(?<![A-Za-z0-9_./-])%1(?=/|$)").arg(escaped));
    return value.replace(pattern, QString::fromLatin1(RuntimeMount));
}

QStringList hostDesktopMounts(const Account &account)
{
    QStringList result{QString::fromLatin1(HostSocketMarker)};
    const QString runtime = runtimeHome(account);
    if (!runtime.isEmpty()) result << QStringLiteral("lxc.mount.entry = %1 %2 none rbind,create=dir,rslave 0 0").arg(escapeMountPath(runtime), QString::fromLatin1(RuntimeMount).mid(1));
    if (QFileInfo(QStringLiteral("/tmp/.X11-unix")).isDir()) result << QStringLiteral("lxc.mount.entry = /tmp/.X11-unix %1 none bind,create=dir 0 0").arg(QString::fromLatin1(X11Mount).mid(1));
    return result.size() > 1 ? result : QStringList{};
}

bool ensureHostDesktopMounts(const Account &account)
{
    const QString original = QString::fromUtf8(readFile(configPath()));
    const auto section = hostDesktopMounts(account); if (section.isEmpty()) return false;
    QStringList lines = original.trimmed().split(QLatin1Char('\n'));
    QStringList keep;
    for (const auto &line : lines) {
        const auto fields = line.split(QRegularExpression(QStringLiteral("\\s+")));
        if (line == QLatin1String(HostSocketMarker)) continue;
        if (fields.size() >= 4 && fields[0] == QLatin1String("lxc.mount.entry") && fields[1] == QLatin1String("=") &&
            (fields[3] == QString::fromLatin1(RuntimeMount).mid(1) || fields[3] == QString::fromLatin1(X11Mount).mid(1))) continue;
        keep << line;
    }
    keep += section;
    const QString updated = keep.join(QLatin1Char('\n')) + QLatin1Char('\n');
    if (updated == original) return false;
    writeConfig(keep); return true;
}

QString attach(const QStringList &arguments, const Progress &progress = {})
{
    QStringList args{QStringLiteral("--name"), QStringLiteral("vshell"), QStringLiteral("--lxcpath"), lxcPath(),
        QStringLiteral("--clear-env"), QStringLiteral("--set-var"), QStringLiteral("HOME=/root"),
        QStringLiteral("--set-var"), QStringLiteral("PATH=/usr/sbin:/usr/bin:/sbin:/bin"), QStringLiteral("--")};
    args += arguments;
    const CommandResult result = runCommand(QStringLiteral("lxc-attach"), args, progress);
    if (result.code) fail(result.output.right(4000).isEmpty() ? QObject::tr("Could not configure the Fedora container.") : result.output.right(4000));
    return result.output;
}

void ensureGuestX11(const Progress &progress = {})
{
    if (!QFileInfo(QStringLiteral("/tmp/.X11-unix")).isDir()) return;
    const QString script = QStringLiteral("set -eu; if [ -d %1 ]; then install -d -m 0755 /etc/tmpfiles.d; printf '%s\\n' 'L+ /tmp/.X11-unix - - - - %1' > /etc/tmpfiles.d/cubelinux-vshell-x11.conf; if [ ! -L /tmp/.X11-unix ] || [ \"$(readlink /tmp/.X11-unix)\" != %1 ]; then systemd-tmpfiles --create /etc/tmpfiles.d/cubelinux-vshell-x11.conf; fi; fi").arg(QString::fromLatin1(X11Mount));
    attach({QStringLiteral("/usr/bin/bash"), QStringLiteral("-ceu"), script}, progress);
}

void ensureGuestRuntimePath(const Account &account, const Progress &progress = {})
{
    const QString runtime = runtimeHome(account); if (runtime.isEmpty()) return;
    const QString script = QStringLiteral("set -eu; target='%1'; source='%2'; if [ -L \"$target\" ]; then [ \"$(readlink \"$target\")\" = \"$source\" ] || { echo 'VShell found an unexpected host runtime path in the guest.' >&2; exit 1; }; exit 0; fi; if [ -d \"$target\" ]; then [ -z \"$(find \"$target\" -mindepth 1 -maxdepth 1 -print -quit)\" ] || { echo 'VShell cannot map the host runtime because its guest path is already occupied.' >&2; exit 1; }; rmdir \"$target\"; elif [ -e \"$target\" ]; then echo 'VShell cannot map the host runtime because its guest path is already occupied.' >&2; exit 1; fi; install -d -m 0755 \"$(dirname \"$target\")\"; ln -s \"$source\" \"$target\"").arg(runtime, QString::fromLatin1(RuntimeMount));
    attach({QStringLiteral("/usr/bin/bash"), QStringLiteral("-ceu"), script}, progress);
}

void waitUntilRunning(const Progress &progress)
{
    QElapsedTimer timer; timer.start();
    while (timer.elapsed() < 90'000) { if (containerRunning()) return; std::this_thread::sleep_for(std::chrono::seconds(1)); }
    fail(QObject::tr("Fedora did not finish starting. Check the LXC log and try setup again."));
}

void waitForNetwork(const Progress &progress)
{
    report(progress, QObject::tr("Connecting Fedora to the network…"));
    QElapsedTimer timer; timer.start(); QString reported;
    while (timer.elapsed() < 30'000) {
        const auto result = runCommand(QStringLiteral("lxc-info"), {QStringLiteral("--name"), QStringLiteral("vshell"), QStringLiteral("--lxcpath"), lxcPath(), QStringLiteral("--ips")}, {}, 5000);
        reported = result.output;
        if (result.code == 0) {
            for (const auto &ip : reported.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts)) {
                in_addr address{}; if (::inet_pton(AF_INET, ip.toLatin1().constData(), &address) == 1 && ntohl(address.s_addr) != INADDR_LOOPBACK && ntohl(address.s_addr) != INADDR_ANY) return;
            }
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    fail(QObject::tr("Fedora did not receive the slirp4netns network configuration within 30 seconds. Check that the container network namespace is available and slirp4netns is running. LXC reported: %1").arg(reported.isEmpty() ? QObject::tr("no IP addresses") : reported));
}

void ensureNetwork(const Progress &progress)
{
    const auto result = runCommand(QStringLiteral("lxc-info"), {QStringLiteral("--name"), QStringLiteral("vshell"), QStringLiteral("--lxcpath"), lxcPath(), QStringLiteral("--pid")}, {}, 5000);
    static const QRegularExpression pidPattern(QStringLiteral("PID:\\s*(\\d+)")); const auto match = pidPattern.match(result.output);
    if (result.code != 0 || !match.hasMatch()) fail(QObject::tr("LXC did not report the running Fedora container process ID."));
    const Account account = currentAccount();
    ensureSlirpRunning(match.captured(1).toLongLong(), account);
    const QString script = QStringLiteral("rm -f /etc/resolv.conf; printf 'nameserver 10.0.2.3\\n' > /etc/resolv.conf");
    attach({QStringLiteral("/usr/bin/bash"), QStringLiteral("-ceu"), script}, progress);
}

void ensureFlathub(const Progress &progress)
{
    if (!isInitialized()) return;
    const Account account = currentAccount();
    const QString home = QStringLiteral("HOME=/home/%1").arg(account.name);
    QStringList args{QStringLiteral("--name"), QStringLiteral("vshell"), QStringLiteral("--lxcpath"), lxcPath(),
        QStringLiteral("--clear-env"), QStringLiteral("--uid"), QString::number(GuestId), QStringLiteral("--gid"), QString::number(GuestId),
        QStringLiteral("--set-var"), home, QStringLiteral("--set-var"), QStringLiteral("USER=%1").arg(account.name),
        QStringLiteral("--set-var"), QStringLiteral("LOGNAME=%1").arg(account.name), QStringLiteral("--set-var"), QStringLiteral("PATH=/usr/local/bin:/usr/bin:/bin"),
        QStringLiteral("--"), QStringLiteral("/usr/bin/flatpak"), QStringLiteral("remote-add"), QStringLiteral("--user"), QStringLiteral("--if-not-exists"),
        QStringLiteral("flathub"), QStringLiteral("https://dl.flathub.org/repo/flathub.flatpakrepo")};
    const auto result = runCommand(QStringLiteral("lxc-attach"), args, {}, 30000);
    if (result.code) report(progress, QObject::tr("Could not configure the user Flathub remote; VShell will retry: %1").arg(result.output.right(1500)));
}

void startContainer(const Progress &progress)
{
    ensureSlirpConfig(); ensureGpuMounts();
    rootlessScope(QStringLiteral("lxc-start"), {QStringLiteral("--name"), QStringLiteral("vshell"), QStringLiteral("--lxcpath"), lxcPath(), QStringLiteral("--daemon")});
    waitUntilRunning(progress); ensureNetwork(progress); ensureFlathub(progress);
}

void stopContainer(const Progress &progress)
{
    if (containerRunning()) rootlessScope(QStringLiteral("lxc-stop"), {QStringLiteral("--name"), QStringLiteral("vshell"), QStringLiteral("--lxcpath"), lxcPath(), QStringLiteral("--timeout"), QStringLiteral("25")});
    stopSlirp(currentAccount());
}

void setInitializedMarker()
{
    QStringList lines = readLines(configPath());
    if (!lines.contains(QStringLiteral("# VShell home bind"))) lines << QStringLiteral("# VShell home bind");
    writeConfig(lines);
}

QString fileHash(const QByteArray &bytes, int chars = 16)
{
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex().left(chars));
}

QJsonArray readJsonArray(const QString &path, bool missingOk = true)
{
    QFile file(path); if (!file.exists() && missingOk) return {};
    if (!file.open(QIODevice::ReadOnly)) fail(QObject::tr("Could not read settings: %1").arg(file.errorString()));
    QJsonParseError error{}; const auto doc = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !doc.isArray()) fail(QObject::tr("Settings have an invalid format."));
    return doc.array();
}

QString sharedMetadataPath() { return QDir(QFileInfo(lxcPath()).dir().absolutePath()).filePath(QStringLiteral("vshell-shared-folders.json")); }
QString forwardingSettingsPath() { return QDir(dataHome()).filePath(QStringLiteral("vshell/port-forwarding.json")); }
QString forwardingStatePath()
{
    const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR");
    return QFileInfo(runtime).isDir() ? QDir(runtime).filePath(QStringLiteral("cubelinux-vshell-port-forwarding.json")) : QString();
}

QStringList sharedPaths()
{
    const auto array = readJsonArray(sharedMetadataPath()); QStringList paths;
    for (const QJsonValue &value : array) {
        const auto object = value.toObject(); const QString path = object.value(QStringLiteral("path")).toString();
        if (path.isEmpty() || !QDir::isAbsolutePath(path)) fail(QObject::tr("Shared-folder settings contain an invalid entry."));
        const QString canonicalPath = QFileInfo(path).canonicalFilePath();
        paths << (canonicalPath.isEmpty() ? QDir::cleanPath(path) : canonicalPath);
    }
    paths.removeDuplicates(); std::sort(paths.begin(), paths.end(), [](const QString &a, const QString &b) { return a.toCaseFolded() < b.toCaseFolded(); });
    return paths;
}

void saveSharedPaths(const QStringList &paths)
{
    if (paths.isEmpty()) { QFile::remove(sharedMetadataPath()); return; }
    QJsonArray array; for (const QString &path : paths) array.append(QJsonObject{{QStringLiteral("id"), fileHash(QFile::encodeName(path))}, {QStringLiteral("path"), path}});
    QDir().mkpath(QFileInfo(sharedMetadataPath()).absolutePath());
    atomicWrite(sharedMetadataPath(), QJsonDocument(array).toJson(QJsonDocument::Indented) + '\n', QFile::ReadOwner | QFile::WriteOwner);
}

void writeSharedMounts(const QStringList &paths)
{
    QStringList lines = readLines(configPath()); QStringList cleaned;
    for (int i = 0; i < lines.size();) {
        if (lines[i] == QLatin1String(SharedSection)) { ++i; while (i < lines.size() && !lines[i].startsWith(QStringLiteral("# VShell "))) ++i; continue; }
        cleaned << lines[i++];
    }
    QStringList block{QString::fromLatin1(SharedSection)};
    for (const QString &path : paths) {
        const QString id = fileHash(QFile::encodeName(path));
        block << QStringLiteral("lxc.mount.entry = %1 mnt/vshell-shares/%2 none bind,create=dir 0 0").arg(escapeMountPath(path), id);
    }
    if (block.size() > 1) {
        int index = cleaned.indexOf(QString::fromLatin1(HostSocketMarker)); if (index < 0) index = cleaned.size();
        for (int i = 0; i < block.size(); ++i) cleaned.insert(index + i, block[i]);
    }
    writeConfig(cleaned);
}

void writeShutdownHook()
{
    const QString hook = QDir(configHome()).filePath(QStringLiteral("plasma-workspace/shutdown/cubelinux-vshell-stop"));
    const QByteArray contents = "#!/bin/sh\n# Stop the cubelinux Fedora container before the Plasma user manager exits.\n/usr/bin/cubelinux-vshell stop >/dev/null 2>&1 || true\n";
    QFile file(hook);
    if (file.exists() && readFile(hook) != contents) return;
    if (readFile(hook) == contents) { QFile::setPermissions(hook, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner | QFile::ReadGroup | QFile::ExeGroup | QFile::ReadOther | QFile::ExeOther); return; }
    QDir().mkpath(QFileInfo(hook).absolutePath()); atomicWrite(hook, contents, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner | QFile::ReadGroup | QFile::ExeGroup | QFile::ReadOther | QFile::ExeOther);
}

void configureGuest(const Account &account, const Progress &progress)
{
    report(progress, QObject::tr("Preparing your Fedora user and network…"));
    const QString user = account.name;
    const QString script = QStringLiteral("set -eu; rm -f /etc/resolv.conf; printf 'nameserver 10.0.2.3\\n' > /etc/resolv.conf; dns_ready=0; for attempt in 1 2 3 4 5; do if getent ahostsv4 mirrors.fedoraproject.org >/dev/null; then dns_ready=1; break; fi; sleep 2; done; if [ \"$dns_ready\" -ne 1 ]; then echo 'Could not resolve package servers through slirp4netns.' >&2; exit 1; fi; if ! rpm -q --quiet iproute; then dnf -y install iproute; fi; gateway=''; attempt=0; while [ \"$attempt\" -lt 30 ]; do gateway=\"$(ip -4 route show default | awk 'NR == 1 {print $3}')\"; if [ -n \"$gateway\" ]; then break; fi; attempt=$((attempt + 1)); sleep 1; done; if [ -z \"$gateway\" ]; then echo 'Fedora did not receive a network gateway after 30 seconds. Current routes and addresses:' >&2; ip -4 route show >&2; ip -4 address show >&2; exit 1; fi; if ! getent group %1 >/dev/null; then groupadd --gid %1 %2; fi; if getent passwd %1 >/dev/null; then test \"$(getent passwd %1 | cut -d: -f1)\" = %2; else useradd --uid %1 --gid %1 --create-home --home-dir /home/%2 --shell /bin/bash %2; fi; usermod --append --groups wheel %2; install -d -m 0750 /etc/sudoers.d; printf '%%s\\n' '%%wheel ALL=(ALL) NOPASSWD: ALL' > /etc/sudoers.d/90-vshell; chmod 0440 /etc/sudoers.d/90-vshell").arg(GuestId).arg(user);
    attach({QStringLiteral("/usr/bin/bash"), QStringLiteral("-ceu"), script}, progress);
}

void removePartialContainer()
{
    const QString root = lxcPath(); const QString path = QDir(root).filePath(QStringLiteral("vshell"));
    const QFileInfo info(path);
    if (!info.exists() && !info.isSymLink()) return;
    const QString canonicalRoot = QFileInfo(root).canonicalFilePath(); const QString canonicalContainer = info.canonicalFilePath();
    if (canonicalContainer.isEmpty() || QFileInfo(canonicalContainer).dir().canonicalPath() != canonicalRoot || QFileInfo(canonicalContainer).fileName() != QLatin1String("vshell"))
        fail(QObject::tr("Refusing to remove an unexpected LXC container path."));
    QDir(canonicalContainer).removeRecursively();
}
}

QString homePath() { return QFileInfo(QDir::homePath()).canonicalFilePath(); }
QString lxcPath() { return QDir(qEnvironmentVariable("XDG_DATA_HOME", QDir::home().filePath(QStringLiteral(".local/share")))).filePath(QStringLiteral("vshell/containers")); }
QString configPath() { return QDir(lxcPath()).filePath(QStringLiteral("vshell/config")); }
QString rootfsPath() { return QDir(lxcPath()).filePath(QStringLiteral("vshell/rootfs")); }
bool isInitialized()
{
    if (!QFileInfo(configPath()).isFile() || !QFileInfo(rootfsPath()).isDir()) return false;
    return readFile(configPath()).contains("# VShell home bind");
}
QString status() { if (!isInitialized()) return QStringLiteral("not-set-up"); return containerRunning() ? QStringLiteral("running") : QStringLiteral("stopped"); }
void installShutdownHook() { writeShutdownHook(); }
void installRuntimeAutostart()
{
    const QString entry = QDir(configHome()).filePath(QStringLiteral("autostart/org.cubelinux.VShellRuntime.desktop"));
    const QString marker = QDir(configHome()).filePath(QStringLiteral("cubelinux-vshell/runtime-autostart-migrated"));
    if (QFileInfo::exists(marker)) return;
    const QByteArray contents = "[Desktop Entry]\nType=Application\nName=Virtual Shell Runtime\nComment=Start the initialized cubelinux Runtime for this desktop session\nExec=/usr/bin/cubelinux-vshell start\nOnlyShowIn=KDE;\nX-KDE-autostart-after=panel\nX-CubeLinux-Managed=true\n";
    QDir().mkpath(QFileInfo(entry).absolutePath()); if (!QFileInfo::exists(entry)) atomicWrite(entry, contents, QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup | QFile::ReadOther);
    QDir().mkpath(QFileInfo(marker).absolutePath()); QFile f(marker); f.open(QIODevice::WriteOnly | QIODevice::Append); f.close();
}
void removeRuntimeAutostart()
{
    const QString entry = QDir(configHome()).filePath(QStringLiteral("autostart/org.cubelinux.VShellRuntime.desktop"));
    const QString marker = QDir(configHome()).filePath(QStringLiteral("cubelinux-vshell/runtime-autostart-migrated"));
    const auto contents = readFile(entry); if (contents.contains("X-CubeLinux-Managed=true")) QFile::remove(entry);
    QFile::remove(marker);
}
bool startRuntime(const Progress &progress)
{
    if (!isInitialized()) return false;
    const Account account = currentAccount();
    const bool changed = ensureSlirpConfig() | ensureGpuMounts() | ensureHostDesktopMounts(account);
    bool running = containerRunning();
    if (changed && running) { report(progress, QObject::tr("Restarting the cubelinux Runtime to apply session settings...")); stopContainer(progress); running = false; }
    if (!running) startContainer(progress); else ensureNetwork(progress);
    ensureGuestRuntimePath(account, progress); ensureGuestX11(progress); return true;
}
void stop(const Progress &progress) { if (!isInitialized()) fail(QObject::tr("Virtual Shell is not set up yet.")); stopContainer(progress); }

int enter()
{
    if (!isInitialized()) {
        if (qEnvironmentVariableIsSet("DISPLAY") || qEnvironmentVariableIsSet("WAYLAND_DISPLAY")) {
            QProcess::startDetached(QStringLiteral("/usr/bin/cubelinux-vshell"), {});
            return 0;
        }
        fail(QObject::tr("Virtual Shell is not set up yet. Open it from the application menu first."));
    }
    startRuntime();
    const Account account = currentAccount();
    QStringList args{QStringLiteral("--name"), QStringLiteral("vshell"), QStringLiteral("--lxcpath"), lxcPath(),
        QStringLiteral("--clear-env"), QStringLiteral("--uid"), QString::number(GuestId), QStringLiteral("--gid"), QString::number(GuestId),
        QStringLiteral("--set-var"), QStringLiteral("HOME=/home/%1").arg(account.name),
        QStringLiteral("--set-var"), QStringLiteral("USER=%1").arg(account.name),
        QStringLiteral("--set-var"), QStringLiteral("LOGNAME=%1").arg(account.name),
        QStringLiteral("--set-var"), QStringLiteral("PATH=/usr/local/bin:/usr/bin:/usr/local/sbin:/usr/sbin:/bin:/sbin"),
        QStringLiteral("--set-var"), QStringLiteral("XDG_DATA_DIRS=/usr/local/share:/usr/share")};
    const QString runtime = runtimeHome(account);
    if (!runtime.isEmpty()) args << QStringLiteral("--set-var") << QStringLiteral("XDG_RUNTIME_DIR=%1").arg(QString::fromLatin1(RuntimeMount));
    const QStringList variables{QStringLiteral("DISPLAY"), QStringLiteral("WAYLAND_DISPLAY"), QStringLiteral("XAUTHORITY"),
        QStringLiteral("DBUS_SESSION_BUS_ADDRESS"), QStringLiteral("PULSE_SERVER"), QStringLiteral("PIPEWIRE_REMOTE"),
        QStringLiteral("XDG_SESSION_TYPE"), QStringLiteral("XDG_CURRENT_DESKTOP"), QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("LANG")};
    for (const QString &name : variables) {
        const QString value = qEnvironmentVariable(name.toLocal8Bit().constData());
        if (!value.isEmpty()) args << QStringLiteral("--set-var") << QStringLiteral("%1=%2").arg(name, hostRuntimeValue(value, runtime));
    }
    args << QStringLiteral("--") << QStringLiteral("/bin/bash") << QStringLiteral("--login") << QStringLiteral("-c") << QStringLiteral("cd \"$HOME\"; exec /bin/bash -i");
    QProcess process;
    process.setProgram(QStringLiteral("lxc-attach")); process.setArguments(args); process.setProcessChannelMode(QProcess::ForwardedChannels);
    process.start();
    if (!process.waitForStarted()) fail(process.errorString());
    process.waitForFinished(-1);
    return process.exitCode();
}

void initialize(const Progress &progress)
{
    if (isInitialized()) {
        const bool changed = ensureSlirpConfig() | ensureGpuMounts();
        if (changed && containerRunning()) { report(progress, QObject::tr("Updating Fedora's container settings…")); stopContainer(progress); startContainer(progress); }
        else if (containerRunning()) { ensureNetwork(progress); ensureFlathub(progress); }
        try { installRuntimeAutostart(); } catch (...) { }
        report(progress, QObject::tr("Fedora Virtual Shell is already set up."));
        return;
    }
    const Account account = currentAccount();
    const bool networkConfigChanged = ensureSlirpConfig();
    const QString lxcCreate = findExecutable(QStringLiteral("lxc-create"));
    if (userRange(QStringLiteral("/etc/subuid"), account, account.uid).has_value() && userRange(QStringLiteral("/etc/subgid"), account, account.gid).has_value()) {
        report(progress, QObject::tr("Rootless container ID mappings are ready."));
    } else {
        report(progress, QObject::tr("Requesting one-time permission to prepare rootless containers…"));
        const QString helper = QStringLiteral("/usr/libexec/cubelinux-vshell-host-setup");
        if (!QFileInfo(helper).isFile()) fail(QObject::tr("The LXC host setup helper is missing. Install the current cubelinux image and try again."));
        runChecked(QStringLiteral("pkexec"), {helper}, progress);
    }
    report(progress, QObject::tr("Checking your rootless container ID mappings…"));
    const auto ranges = idRanges(account);
    const QString root = lxcPath(); QDir().mkpath(root);
    const QString config = configPath();
    if (!QFileInfo::exists(config)) {
        report(progress, QObject::tr("Downloading the cubelinux Runtime image from GHCR…"));
        QTemporaryDir temporary(QStringLiteral("cubelinux-vshell-XXXXXX"));
        if (!temporary.isValid()) fail(QObject::tr("Could not create a temporary LXC config directory."));
        const QString createConfig = QDir(temporary.path()).filePath(QStringLiteral("lxc.conf"));
        QStringList mappings{QStringLiteral("# VShell cubelinux Runtime OCI rootfs"), QStringLiteral("lxc.net.0.type = empty")};
        const int tail = IdCount - GuestId - 1;
        mappings << QStringLiteral("lxc.idmap = u 0 %1 %2").arg(ranges.first.start).arg(GuestId)
                 << QStringLiteral("lxc.idmap = u %1 %2 1").arg(GuestId).arg(account.uid)
                 << QStringLiteral("lxc.idmap = u %1 %2 %3").arg(GuestId + 1).arg(ranges.first.start + GuestId).arg(tail)
                 << QStringLiteral("lxc.idmap = g 0 %1 %2").arg(ranges.second.start).arg(GuestId)
                 << QStringLiteral("lxc.idmap = g %1 %2 1").arg(GuestId).arg(account.gid)
                 << QStringLiteral("lxc.idmap = g %1 %2 %3").arg(GuestId + 1).arg(ranges.second.start + GuestId).arg(tail);
        atomicWrite(createConfig, mappings.join(QLatin1Char('\n')).toUtf8() + '\n');
        QStringList createArgs{QStringLiteral("--name"), QStringLiteral("vshell"), QStringLiteral("--lxcpath"), root,
            QStringLiteral("--config"), createConfig, QStringLiteral("--template"), QStringLiteral("oci"), QStringLiteral("--"),
            QStringLiteral("--url"), QString::fromLatin1(RuntimeImage)};
        try { rootlessScope(lxcCreate, createArgs); }
        catch (const std::exception &error) {
            try { removePartialContainer(); } catch (...) { }
            fail(QObject::tr("Could not download or unpack the cubelinux Runtime image from GHCR. Check your internet connection and try again. Details: %1").arg(QString::fromUtf8(error.what())));
        }
        if (!QFileInfo(QDir(root).filePath(QStringLiteral("vshell/rootfs/usr/sbin/init"))).isFile()) {
            removePartialContainer(); fail(QObject::tr("The cubelinux Runtime image does not contain systemd. The incomplete container was removed; try again or report the image build issue."));
        }
        if (!QFileInfo(QDir(root).filePath(QStringLiteral("vshell/rootfs/usr/bin/dnf"))).isFile()) {
            removePartialContainer(); fail(QObject::tr("The cubelinux Runtime image does not contain DNF. The incomplete container was removed; try again or report the image build issue."));
        }
    }
    bool running = containerRunning();
    if (running && networkConfigChanged) { report(progress, QObject::tr("Updating Fedora's user-mode network…")); stopContainer(progress); running = false; }
    if (!running) { report(progress, QObject::tr("Starting Fedora for first-time setup…")); startContainer(progress); }
    else ensureNetwork(progress);
    waitForNetwork(progress);
    configureGuest(account, progress);
    report(progress, QObject::tr("Sharing your home folder…"));
    QStringList configLines = readLines(config);
    const QString homeMount = QStringLiteral("lxc.mount.entry = %1 home/%2 none bind,create=dir 0 0").arg(escapeMountPath(homePath()), account.name);
    if (!configLines.contains(QStringLiteral("# VShell home bind")) && !configLines.contains(homeMount)) configLines << homeMount;
    writeConfig(configLines);
    writeSharedMounts(sharedPaths());
    report(progress, QObject::tr("Connecting Fedora to your desktop session..."));
    ensureHostDesktopMounts(account);
    report(progress, QObject::tr("Restarting Fedora to apply your shared home folder…"));
    stopContainer(progress); startContainer(progress); ensureGuestX11(progress); setInitializedMarker(); ensureFlathub(progress);
    try { installRuntimeAutostart(); } catch (...) { }
    discoverApps(); report(progress, QObject::tr("Fedora Virtual Shell is ready."));
}

void destroyContainer(const Progress &progress)
{
    const QString root = lxcPath(); const QString path = QDir(root).filePath(QStringLiteral("vshell"));
    const bool pathExists = QFileInfo::exists(path) || QFileInfo(path).isSymLink();
    if (!isInitialized() && !pathExists) {
        try { stopContainer(progress); } catch (...) { }
        QFile::remove(sharedMetadataPath()); QFile::remove(forwardingSettingsPath()); clearApps(); removeRuntimeAutostart();
        report(progress, QObject::tr("The Fedora environment is already destroyed.")); return;
    }
    if (containerRunning()) report(progress, QObject::tr("Stopping Fedora before destruction…"));
    stopContainer(progress);
    if (isInitialized()) {
        report(progress, QObject::tr("Destroying the Fedora container and its installed data…"));
        rootlessScope(QStringLiteral("lxc-destroy"), {QStringLiteral("--name"), QStringLiteral("vshell"), QStringLiteral("--lxcpath"), root, QStringLiteral("--force")});
    } else {
        report(progress, QObject::tr("Cleaning up the incomplete Fedora container…")); removePartialContainer();
    }
    QFile::remove(sharedMetadataPath()); QFile::remove(forwardingSettingsPath()); clearApps(); removeRuntimeAutostart();
}

QVariantList listSharedFolders()
{
    QVariantList result;
    for (const QString &path : sharedPaths()) {
        const QFileInfo info(path);
        result.append(QVariantMap{{QStringLiteral("id"), fileHash(QFile::encodeName(path))},
            {QStringLiteral("path"), path}, {QStringLiteral("name"), info.fileName().isEmpty() ? path : info.fileName()},
            {QStringLiteral("mountPath"), QStringLiteral("/mnt/vshell-shares/%1").arg(fileHash(QFile::encodeName(path)))},
            {QStringLiteral("available"), info.isDir() ? QStringLiteral("true") : QStringLiteral("false")} });
    }
    return result;
}

void applySharedFolders(const QStringList &entries, const Progress &progress)
{
    if (!QFileInfo(configPath()).isFile()) fail(QObject::tr("The Fedora environment is not set up yet."));
    const QStringList oldEntries = sharedPaths(); const QByteArray oldConfig = readFile(configPath());
    const bool wasRunning = containerRunning();
    if (wasRunning) { report(progress, QObject::tr("Stopping Fedora to update shared folders…")); stopContainer(progress); }
    try {
        saveSharedPaths(entries); writeSharedMounts(entries);
        if (wasRunning) { report(progress, QObject::tr("Applying folder access and starting Fedora…")); startContainer(progress); ensureGuestX11(progress); }
    } catch (const std::exception &error) {
        QStringList rollbackErrors;
        try { saveSharedPaths(oldEntries); atomicWrite(configPath(), oldConfig, QFileInfo(configPath()).permissions()); }
        catch (const std::exception &rollback) { rollbackErrors << QString::fromUtf8(rollback.what()); }
        if (wasRunning && !containerRunning()) {
            try { startContainer(progress); ensureGuestX11(progress); }
            catch (const std::exception &rollback) { rollbackErrors << QString::fromUtf8(rollback.what()); }
        }
        QString detail = QObject::tr("Could not update shared folders: %1").arg(QString::fromUtf8(error.what()));
        if (!rollbackErrors.isEmpty()) detail += QObject::tr("; rollback also failed: %1").arg(rollbackErrors.join(QStringLiteral("; ")));
        fail(detail);
    }
}

void addSharedFolder(const QString &input, const Progress &progress)
{
    QFileInfo info(input);
    if (!info.exists() || !info.isDir()) fail(QObject::tr("Select a folder to share with Fedora."));
    const QString path = info.canonicalFilePath();
    if (path.isEmpty()) fail(QObject::tr("Could not open the selected folder."));
    if (QDir::cleanPath(path) == QDir::rootPath()) fail(QObject::tr("Sharing the host filesystem root is not allowed."));
    if (path.contains(QRegularExpression(QStringLiteral("[\\r\\n\\0]")))) fail(QObject::tr("This folder path contains characters LXC cannot mount safely."));
    const QString home = homePath();
    if (path == home || path.startsWith(home + QLatin1Char('/'))) fail(QObject::tr("Your home folder and its contents are already shared with Fedora."));
    QStringList entries = sharedPaths();
    if (entries.contains(path)) fail(QObject::tr("That folder is already shared with Fedora."));
    entries << path; std::sort(entries.begin(), entries.end(), [](const QString &a, const QString &b) { return a.toCaseFolded() < b.toCaseFolded(); });
    applySharedFolders(entries, progress);
}

void removeSharedFolder(const QString &id, const Progress &progress)
{
    QStringList entries = sharedPaths();
    const int before = entries.size();
    entries.erase(std::remove_if(entries.begin(), entries.end(), [&id](const QString &path) { return fileHash(QFile::encodeName(path)) == id; }), entries.end());
    if (entries.size() == before) fail(QObject::tr("That shared folder is no longer configured."));
    applySharedFolders(entries, progress);
}

QSet<int> readPublicPorts()
{
    QSet<int> ports; const QString path = forwardingSettingsPath();
    if (!QFileInfo::exists(path)) return ports;
    const QJsonArray values = readJsonArray(path, false);
    for (const auto &value : values) {
        if (!value.isDouble() || value.toInt() < MinimumForwardPort || value.toInt() > 65535) fail(QObject::tr("Port-forwarding settings contain an invalid port."));
        ports.insert(value.toInt());
    }
    return ports;
}

void savePublicPorts(const QSet<int> &ports)
{
    if (ports.isEmpty()) { QFile::remove(forwardingSettingsPath()); return; }
    QDir().mkpath(QFileInfo(forwardingSettingsPath()).absolutePath());
    QList<int> sorted = ports.values(); std::sort(sorted.begin(), sorted.end()); QJsonArray array; for (int port : sorted) array.append(port);
    atomicWrite(forwardingSettingsPath(), QJsonDocument(array).toJson(QJsonDocument::Indented) + '\n', QFile::ReadOwner | QFile::WriteOwner);
}

void setPublicAccess(int port, bool enabled)
{
    if (port < MinimumForwardPort || port > 65535) fail(QObject::tr("Only automatically forwarded ports (1024 and above) can be exposed."));
    QSet<int> ports = readPublicPorts(); if (enabled) ports.insert(port); else ports.remove(port); savePublicPorts(ports);
}

QVariantList listForwardedPorts()
{
    QVariantList result; const QString path = forwardingStatePath();
    if (path.isEmpty() || !QFileInfo::exists(path) || QFileInfo(path).lastModified().secsTo(QDateTime::currentDateTime()) > 15) return result;
    QJsonParseError error{}; const auto document = QJsonDocument::fromJson(readFile(path), &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) return result;
    const QSet<int> publicPorts = [&] { try { return readPublicPorts(); } catch (...) { return QSet<int>{}; } }();
    const QJsonArray ports = document.object().value(QStringLiteral("ports")).toArray();
    for (const QJsonValue &value : ports) {
        if (!value.isObject()) continue;
        QVariantMap row = value.toObject().toVariantMap();
        const int port = row.value(QStringLiteral("port")).toInt(); row.insert(QStringLiteral("publicAccess"), publicPorts.contains(port));
        result << row;
    }
    return result;
}

void writeForwardState(const QVariantList &ports)
{
    const QString path = forwardingStatePath(); if (path.isEmpty()) return;
    QJsonArray values; for (const auto &row : ports) values.append(QJsonObject::fromVariantMap(row.toMap()));
    QDir().mkpath(QFileInfo(path).absolutePath());
    atomicWrite(path, QJsonDocument(QJsonObject{{QStringLiteral("updated"), QDateTime::currentSecsSinceEpoch()}, {QStringLiteral("ports"), values}}).toJson(QJsonDocument::Indented) + '\n', QFile::ReadOwner | QFile::WriteOwner);
}

QSet<int> listeningTcpPorts()
{
    const auto result = runCommand(QStringLiteral("lxc-attach"), {QStringLiteral("--name"), QStringLiteral("vshell"), QStringLiteral("--lxcpath"), lxcPath(),
        QStringLiteral("--clear-env"), QStringLiteral("--"), QStringLiteral("/usr/bin/cat"), QStringLiteral("/proc/net/tcp"), QStringLiteral("/proc/net/tcp6")}, {}, 5000);
    QSet<int> ports; if (result.code) return ports;
    const auto lines = result.output.split(QLatin1Char('\n'));
    for (int i = 1; i < lines.size(); ++i) {
        const auto fields = lines[i].split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
        if (fields.size() < 4 || fields[3] != QLatin1String("0A")) continue;
        const auto parts = fields[1].split(QLatin1Char(':')); if (parts.size() != 2) continue;
        bool ok = false; const int port = parts[1].toInt(&ok, 16); if (!ok || port < MinimumForwardPort || port == 5355 || port > 65535) continue;
        const QByteArray raw = QByteArray::fromHex(parts[0].toLatin1());
        const bool wildcard = raw.isEmpty() || std::all_of(raw.cbegin(), raw.cend(), [](char ch) { return ch == 0; });
        bool interfaceBound = false;
        if (raw.size() == 4) {
            QByteArray address = raw; std::reverse(address.begin(), address.end()); char text[INET_ADDRSTRLEN]{};
            ::inet_ntop(AF_INET, address.constData(), text, sizeof(text)); interfaceBound = QString::fromLatin1(text) == QLatin1String(SlirpGuestIpv4);
        }
        if (wildcard || interfaceBound) ports.insert(port);
    }
    return ports;
}

QJsonArray hostForwardings(const Account &account)
{
    const auto doc = QJsonDocument::fromJson(apiRequest(QJsonObject{{QStringLiteral("execute"), QStringLiteral("list_hostfwd")}}, account).toUtf8());
    auto response = doc.object().value(QStringLiteral("return")).toObject(); if (response.isEmpty()) response = doc.object();
    const auto entries = response.value(QStringLiteral("entries"));
    if (!entries.isArray()) fail(QObject::tr("slirp4netns returned an invalid forwarded-port list."));
    return entries.toArray();
}

void removeForwarding(const QJsonObject &entry, const Account &account)
{
    if (!entry.value(QStringLiteral("id")).isDouble()) fail(QObject::tr("slirp4netns returned a forwarded port without a valid ID."));
    apiRequest(QJsonObject{{QStringLiteral("execute"), QStringLiteral("remove_hostfwd")},
        {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("id"), entry.value(QStringLiteral("id"))}}}}, account);
}

void addForwarding(int port, const QString &address, const Account &account)
{
    apiRequest(QJsonObject{{QStringLiteral("execute"), QStringLiteral("add_hostfwd")},
        {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("proto"), QStringLiteral("tcp")},
            {QStringLiteral("host_addr"), address}, {QStringLiteral("host_port"), port},
            {QStringLiteral("guest_addr"), QString::fromLatin1(SlirpGuestIpv4)}, {QStringLiteral("guest_port"), port}}}}, account);
}

void refreshForwarding()
{
    if (!containerRunning()) { try { stopSlirp(currentAccount()); } catch (...) {} writeForwardState({}); return; }
    const Account account = currentAccount();
    const QSet<int> ports = listeningTcpPorts(); QSet<int> publicPorts;
    QString settingsError; try { publicPorts = readPublicPorts(); } catch (const std::exception &error) { settingsError = QString::fromUtf8(error.what()); }
    QMap<int, QString> desired; for (int port : ports) desired.insert(port, publicPorts.contains(port) ? QStringLiteral("0.0.0.0") : QStringLiteral("127.0.0.1"));
    QMap<int, QString> errors; QJsonArray entries;
    try { entries = hostForwardings(account); }
    catch (const std::exception &error) { for (auto it = desired.cbegin(); it != desired.cend(); ++it) errors.insert(it.key(), QString::fromUtf8(error.what())); }
    QMap<int, QJsonObject> retained;
    for (const auto &value : entries) {
        const auto entry = value.toObject(); if (entry.value(QStringLiteral("proto")).toString() != QLatin1String("tcp")) continue;
        const int port = entry.value(QStringLiteral("host_port")).toInt(-1); const QString address = entry.value(QStringLiteral("host_addr")).toString(QStringLiteral("0.0.0.0"));
        if (port < 0 || desired.value(port) != address || retained.contains(port)) {
            try { removeForwarding(entry, account); } catch (const std::exception &error) { if (port >= 0) errors.insert(port, QString::fromUtf8(error.what())); }
            continue;
        }
        retained.insert(port, entry);
    }
    for (auto it = desired.cbegin(); it != desired.cend(); ++it) {
        if (retained.contains(it.key())) continue;
        try { addForwarding(it.key(), it.value(), account); }
        catch (const std::exception &error) { errors.insert(it.key(), QString::fromUtf8(error.what())); }
    }
    QVariantList rows;
    for (auto it = desired.cbegin(); it != desired.cend(); ++it) {
        rows << QVariantMap{{QStringLiteral("port"), it.key()}, {QStringLiteral("protocol"), QStringLiteral("TCP")},
            {QStringLiteral("hostAddress"), QStringLiteral("localhost:%1").arg(it.key())},
            {QStringLiteral("publicAccess"), it.value() == QLatin1String("0.0.0.0")},
            {QStringLiteral("status"), errors.contains(it.key()) ? QStringLiteral("Unavailable") : QStringLiteral("Forwarding")},
            {QStringLiteral("error"), errors.value(it.key(), settingsError)}};
    }
    writeForwardState(rows);
}

QMap<QString, QString> desktopValues(const QString &path)
{
    QMap<QString, QString> values; QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text) || file.size() > 1024 * 1024) return values;
    QTextStream in(&file); bool inEntry = false;
    while (!in.atEnd()) {
        const QString line = in.readLine().trimmed();
        if (line.startsWith(QLatin1Char('[')) && line.endsWith(QLatin1Char(']'))) { inEntry = line == QLatin1String("[Desktop Entry]"); continue; }
        if (!inEntry || line.startsWith(QLatin1Char('#'))) continue;
        const qsizetype eq = line.indexOf(QLatin1Char('=')); if (eq > 0) values.insert(line.left(eq), line.mid(eq + 1));
    }
    return values;
}

QString displayName(const QMap<QString, QString> &values)
{
    QString lang = qEnvironmentVariable("LANG").section(QLatin1Char('.'), 0, 0).section(QLatin1Char('@'), 0, 0);
    QString name = values.value(QStringLiteral("Name[%1]").arg(lang));
    if (name.isEmpty()) name = values.value(QStringLiteral("Name[%1]").arg(lang.section(QLatin1Char('_'), 0, 0)));
    if (name.isEmpty()) name = values.value(QStringLiteral("Name"));
    return name;
}

QStringList appSourceFiles(const QString &rootfs)
{
    QStringList dirs{QDir(rootfs).filePath(QStringLiteral("usr/share/applications")),
        QDir(rootfs).filePath(QStringLiteral("usr/local/share/applications")),
        QDir(rootfs).filePath(QStringLiteral("var/lib/flatpak/exports/share/applications")),
        QDir::home().filePath(QStringLiteral(".local/share/flatpak/exports/share/applications"))};
    QStringList files;
    for (const QString &dir : dirs) {
        if (!QFileInfo(dir).isDir()) continue;
        QDirIterator it(dir, {QStringLiteral("*.desktop")}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) { const QString file = it.next(); if (!files.contains(file)) files << file; }
    }
    std::sort(files.begin(), files.end()); return files;
}

QString guestDesktopPath(const QString &rootfs, const QString &source, const Account &account)
{
    const QString root = QFileInfo(rootfs).canonicalFilePath(); const QString home = homePath();
    QString relative; QString allowed;
    if (source.startsWith(root + QLatin1Char('/'))) { relative = QDir(root).relativeFilePath(source); allowed = root; }
    else if (source.startsWith(home + QLatin1Char('/'))) { relative = QDir(home).relativeFilePath(source); allowed = home; relative = QStringLiteral("home/%1/%2").arg(account.name, relative); }
    else return {};
    const QString resolved = QFileInfo(source).canonicalFilePath();
    if (resolved.isEmpty() || !(resolved == allowed || resolved.startsWith(allowed + QLatin1Char('/')))) return {};
    return relative;
}

QString iconSource(const QString &rootfs, const QString &icon)
{
    if (icon.isEmpty()) return {};
    QStringList candidates; const QFileInfo provided(icon);
    if (provided.isAbsolute()) candidates << QDir(rootfs).filePath(icon.mid(1));
    else {
        QStringList extensions{QStringLiteral(".svg"), QStringLiteral(".png"), QStringLiteral(".xpm")};
        if (!provided.suffix().isEmpty()) extensions = {QStringLiteral(".") + provided.suffix()};
        for (const auto &ext : extensions) candidates << QDir(rootfs).filePath(QStringLiteral("usr/share/pixmaps/%1%2").arg(provided.completeBaseName(), ext));
        const QStringList roots{QDir(rootfs).filePath(QStringLiteral("usr/share/icons/hicolor")),
            QDir(rootfs).filePath(QStringLiteral("usr/share/icons/Fedora")),
            QDir(rootfs).filePath(QStringLiteral("var/lib/flatpak/exports/share/icons/hicolor")),
            QDir::home().filePath(QStringLiteral(".local/share/flatpak/exports/share/icons/hicolor"))};
        const QStringList sizes{QStringLiteral("scalable/apps"), QStringLiteral("256x256/apps"), QStringLiteral("128x128/apps"),
            QStringLiteral("64x64/apps"), QStringLiteral("48x48/apps"), QStringLiteral("32x32/apps"), QStringLiteral("apps")};
        for (const auto &root : roots) for (const auto &size : sizes) {
            QDir dir(QDir(root).filePath(size));
            const auto matches = dir.entryList({provided.completeBaseName() + QStringLiteral(".*")}, QDir::Files, QDir::Name);
            for (const auto &match : matches) candidates << dir.filePath(match);
        }
    }
    const QString root = QFileInfo(rootfs).canonicalFilePath(), home = homePath();
    for (const auto &candidate : candidates) {
        const QFileInfo info(candidate); const QString resolved = info.canonicalFilePath();
        if (resolved.isEmpty() || !info.isFile()) continue;
        if (!(resolved.startsWith(root + QLatin1Char('/')) || resolved.startsWith(home + QLatin1Char('/')))) continue;
        const QString suffix = info.suffix().toLower();
        if (suffix == QLatin1String("svg") || suffix == QLatin1String("png") || suffix == QLatin1String("xpm")) return resolved;
    }
    return {};
}

QJsonArray collectLaunchers(const QString &rootfs)
{
    QJsonArray launchers; const Account account = currentAccount();
    const QString icons = QDir(dataHome()).filePath(QStringLiteral("icons/hicolor/scalable/apps"));
    for (const auto &source : appSourceFiles(rootfs)) {
        const auto values = desktopValues(source); const QString name = displayName(values);
        if (values.value(QStringLiteral("Type")) != QLatin1String("Application") || name.isEmpty() || values.value(QStringLiteral("Exec")).isEmpty() ||
            values.value(QStringLiteral("Hidden")).compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0 ||
            values.value(QStringLiteral("NoDisplay")).compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0) continue;
        const QString relative = guestDesktopPath(rootfs, source, account); if (relative.isEmpty()) continue;
        const QString appHash = fileHash(relative.toUtf8(), 20);
        const QString icon = iconSource(rootfs, values.value(QStringLiteral("Icon")));
        if (!icon.isEmpty()) {
            QDir().mkpath(icons); const QString ext = QFileInfo(icon).suffix().toLower();
            QFile::remove(QDir(icons).filePath(QStringLiteral("cubelinux-vshell-fedora-%1.%2").arg(appHash, ext)));
            QFile::copy(icon, QDir(icons).filePath(QStringLiteral("cubelinux-vshell-fedora-%1.%2").arg(appHash, ext)));
        }
        launchers.append(QJsonObject{{QStringLiteral("path"), relative}, {QStringLiteral("has_icon"), !icon.isEmpty()}, {QStringLiteral("name"), name}});
    }
    return launchers;
}

void pinDiscover(const QJsonArray &launchers)
{
    QJsonObject discover;
    for (const auto &value : launchers) {
        const auto item = value.toObject();
        if (item.value(QStringLiteral("name")).toString().trimmed().compare(QStringLiteral("Discover"), Qt::CaseInsensitive) == 0 ||
            QFileInfo(item.value(QStringLiteral("path")).toString()).fileName() == QLatin1String("org.kde.discover.desktop")) { discover = item; break; }
    }
    if (discover.isEmpty()) return;
    const QString id = fileHash(discover.value(QStringLiteral("path")).toString().toUtf8(), 20);
    const QString desktopId = QStringLiteral("org.cubelinux.VShell.Fedora.%1.%2.desktop").arg(::getuid()).arg(id);
    QString qdbus = QStandardPaths::findExecutable(QStringLiteral("qdbus6")); if (qdbus.isEmpty()) qdbus = QStandardPaths::findExecutable(QStringLiteral("qdbus"));
    if (qdbus.isEmpty()) { qWarning() << "VShell cannot pin Fedora Discover; qdbus is unavailable"; return; }
    const QString script = QStringLiteral("const launcher = \\\"applications:%1\\\"; panelIds.forEach(function (panelId) { const panel = panelById(panelId); if (!panel) return; panel.widgetIds.forEach(function (widgetId) { const widget = panel.widgetById(widgetId); if (!widget || (widget.type !== \\\"org.kde.plasma.taskmanager\\\" && widget.type !== \\\"org.kde.plasma.icontasks\\\")) return; widget.currentConfigGroup = [\\\"General\\\"]; const entries = String(widget.readConfig(\\\"launchers\\\") || \\\"\\\").split(\\\",\\\").map(function (entry) { return entry.trim(); }).filter(Boolean); if (entries.indexOf(launcher) === -1) { entries.push(launcher); widget.writeConfig(\\\"launchers\\\", entries.join(\\\",\\\")); widget.reloadConfig(); } }); });").arg(desktopId);
    const auto result = runCommand(qdbus, {QStringLiteral("org.kde.plasmashell"), QStringLiteral("/PlasmaShell"), QStringLiteral("org.kde.PlasmaShell.evaluateScript"), script}, {}, 15000);
    if (result.code) qWarning().noquote() << "VShell could not pin Fedora Discover:" << result.output;
}

void syncLauncherHelper(const QString &rootfs, const QJsonArray &launchers)
{
    const QString helper = QStringLiteral("/usr/libexec/cubelinux-vshell-launcher-sync");
    if (!QFileInfo(helper).isFile()) { if (!launchers.isEmpty()) qWarning() << "VShell launcher sync helper is unavailable"; return; }
    QJsonObject request{{QStringLiteral("rootfs"), rootfs.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(rootfs)}, {QStringLiteral("launchers"), launchers}};
    QProcess process; process.setProgram(QStringLiteral("pkexec")); process.setArguments({helper}); process.setProcessChannelMode(QProcess::MergedChannels);
    process.start(); if (!process.waitForStarted(10000)) { qWarning() << process.errorString(); return; }
    process.write(QJsonDocument(request).toJson(QJsonDocument::Compact)); process.closeWriteChannel();
    if (!process.waitForFinished(35000) || process.exitCode() != 0) { qWarning().noquote() << "VShell could not synchronize app launchers:" << QString::fromUtf8(process.readAll()); return; }
    const QString cache = QStandardPaths::findExecutable(QStringLiteral("kbuildsycoca6")); if (!cache.isEmpty()) runCommand(cache, {QStringLiteral("--noincremental")}, {}, 30000);
    pinDiscover(launchers);
}

void discoverApps()
{
    const QString root = rootfsPath(); const QJsonArray launchers = collectLaunchers(root);
    const QString appDir = QDir(dataHome()).filePath(QStringLiteral("applications"));
    QDirIterator legacy(appDir, {QStringLiteral("org.cubelinux.VShell.Fedora.*.desktop")}, QDir::Files);
    while (legacy.hasNext()) { const QString file = legacy.next(); if (readFile(file).contains(LauncherMarker)) QFile::remove(file); }
    QSet<QString> live; for (const auto &value : launchers) live.insert(fileHash(value.toObject().value(QStringLiteral("path")).toString().toUtf8(), 20));
    const QString iconDir = QDir(dataHome()).filePath(QStringLiteral("icons/hicolor/scalable/apps"));
    QDirIterator icons(iconDir, {QStringLiteral("cubelinux-vshell-fedora-*")}, QDir::Files);
    while (icons.hasNext()) { const QString file = icons.next(); const QString id = QFileInfo(file).completeBaseName().mid(QStringLiteral("cubelinux-vshell-fedora-").size()); if (!live.contains(id)) QFile::remove(file); }
    syncLauncherHelper(QFileInfo(root).isDir() ? QFileInfo(root).canonicalFilePath() : QString(), launchers);
}

void clearApps()
{
    const QString appDir = QDir(dataHome()).filePath(QStringLiteral("applications"));
    QDirIterator entries(appDir, {QStringLiteral("org.cubelinux.VShell.Fedora.*.desktop")}, QDir::Files);
    while (entries.hasNext()) { const QString path = entries.next(); if (readFile(path).contains(LauncherMarker)) QFile::remove(path); }
    const QString iconDir = QDir(dataHome()).filePath(QStringLiteral("icons/hicolor/scalable/apps"));
    QDirIterator icons(iconDir, {QStringLiteral("cubelinux-vshell-fedora-*")}, QDir::Files);
    while (icons.hasNext()) QFile::remove(icons.next());
    syncLauncherHelper({}, {});
}

void watchApps()
{
    QString previous; const QString root = rootfsPath();
    while (true) {
        QString fingerprint;
        const QFileInfo rootInfo(root); fingerprint += rootInfo.exists() ? QStringLiteral("%1:%2:%3\n").arg(rootInfo.fileName()).arg(rootInfo.birthTime().toMSecsSinceEpoch()).arg(rootInfo.lastModified().toMSecsSinceEpoch()) : QStringLiteral("missing\n");
        for (const QString &source : appSourceFiles(root)) { const QFileInfo info(source); fingerprint += QStringLiteral("%1\0%2\0%3\n").arg(source, info.canonicalFilePath()).arg(info.lastModified().toMSecsSinceEpoch()).arg(info.size()); }
        if (fingerprint != previous) { discoverApps(); previous = fingerprint; }
        try { refreshForwarding(); } catch (const std::exception &error) { qWarning().noquote() << "VShell forwarding refresh failed:" << error.what(); }
        std::this_thread::sleep_for(std::chrono::seconds(4));
    }
}

int launchApp(const QString &desktopFile, const QStringList &files)
{
    if (!isInitialized()) fail(QObject::tr("Virtual Shell is not set up yet. Open it from the application menu first."));
    const Account account = currentAccount();
    if (QDir::isAbsolutePath(desktopFile) || desktopFile.split(QLatin1Char('/')).contains(QStringLiteral(".."))) fail(QObject::tr("Invalid Fedora desktop application identifier."));
    const QString root = QFileInfo(rootfsPath()).canonicalFilePath();
    const QString userPrefix = QStringLiteral("home/%1/.local/share/flatpak/exports/share/applications/").arg(account.name);
    QString source;
    if (desktopFile.startsWith(userPrefix)) source = QFileInfo(QDir(homePath()).filePath(QStringLiteral(".local/share/flatpak/exports/share/applications/%1").arg(desktopFile.mid(userPrefix.size())))).canonicalFilePath();
    else source = QFileInfo(QDir(root).filePath(desktopFile)).canonicalFilePath();
    const QString allowedRoot = desktopFile.startsWith(userPrefix) ? homePath() : root;
    if (source.isEmpty() || !(source == allowedRoot || source.startsWith(allowedRoot + QLatin1Char('/')))) fail(QObject::tr("Invalid Fedora desktop application identifier."));
    const auto values = desktopValues(source);
    if (values.value(QStringLiteral("Type")) != QLatin1String("Application") || values.value(QStringLiteral("Exec")).isEmpty()) fail(QObject::tr("The Fedora application entry is missing or cannot be launched."));
    const bool changed = ensureSlirpConfig() | ensureGpuMounts() | ensureHostDesktopMounts(account);
    bool running = containerRunning(); if (changed && running) { stopContainer({}); running = false; }
    if (!running) startContainer({}); else ensureNetwork({}); ensureGuestX11({});
    const QString guestDesktop = QLatin1Char('/') + desktopFile;
    QStringList command{QStringLiteral("--name"), QStringLiteral("vshell"), QStringLiteral("--lxcpath"), lxcPath(), QStringLiteral("--clear-env"),
        QStringLiteral("--uid"), QString::number(GuestId), QStringLiteral("--gid"), QString::number(GuestId),
        QStringLiteral("--set-var"), QStringLiteral("HOME=/home/%1").arg(account.name), QStringLiteral("--set-var"), QStringLiteral("USER=%1").arg(account.name),
        QStringLiteral("--set-var"), QStringLiteral("LOGNAME=%1").arg(account.name), QStringLiteral("--set-var"), QStringLiteral("PATH=/usr/local/bin:/usr/bin:/usr/local/sbin:/usr/sbin:/bin:/sbin"),
        QStringLiteral("--set-var"), QStringLiteral("XDG_DATA_DIRS=/usr/local/share:/usr/share")};
    const QString runtime = runtimeHome(account); if (!runtime.isEmpty()) command << QStringLiteral("--set-var") << QStringLiteral("XDG_RUNTIME_DIR=%1").arg(QString::fromLatin1(RuntimeMount));
    const QStringList vars{QStringLiteral("DISPLAY"), QStringLiteral("WAYLAND_DISPLAY"), QStringLiteral("XAUTHORITY"), QStringLiteral("DBUS_SESSION_BUS_ADDRESS"), QStringLiteral("PULSE_SERVER"), QStringLiteral("PIPEWIRE_REMOTE"), QStringLiteral("XDG_SESSION_TYPE"), QStringLiteral("XDG_CURRENT_DESKTOP"), QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("LANG"), QStringLiteral("LC_ALL"), QStringLiteral("LC_CTYPE")};
    for (const auto &name : vars) { const QString value = qEnvironmentVariable(name.toLocal8Bit().constData()); if (!value.isEmpty()) command << QStringLiteral("--set-var") << QStringLiteral("%1=%2").arg(name, hostRuntimeValue(value, runtime)); }
    QStringList argv = QProcess::splitCommand(values.value(QStringLiteral("Exec")));
    if (argv.isEmpty()) fail(QObject::tr("The Fedora app has an invalid Exec entry."));
    QStringList expanded;
    for (const QString &token : argv) {
        if (token == QLatin1String("%F") || token == QLatin1String("%U")) { expanded += files; continue; }
        if (token == QLatin1String("%f") || token == QLatin1String("%u")) { if (!files.isEmpty()) expanded << files.first(); continue; }
        if (token == QLatin1String("%i")) { if (!values.value(QStringLiteral("Icon")).isEmpty()) expanded << QStringLiteral("--icon") << values.value(QStringLiteral("Icon")); continue; }
        QString output; for (qsizetype i = 0; i < token.size(); ++i) {
            if (token[i] != QLatin1Char('%') || i + 1 >= token.size()) { output += token[i]; continue; }
            const QChar code = token[++i]; if (code == QLatin1Char('%')) output += QLatin1Char('%');
            else if (code == QLatin1Char('c')) output += displayName(values);
            else if (code == QLatin1Char('k')) output += guestDesktop;
            else if (QStringLiteral("fFuU").contains(code) && !files.isEmpty()) output += files.first();
        }
        if (!output.isEmpty()) expanded << output;
    }
    if (expanded.isEmpty()) fail(QObject::tr("The Fedora app's Exec entry did not contain a program."));
    QString program = QFileInfo(expanded.first()).fileName();
    if (program == QLatin1String("flatpak")) ensureGuestRuntimePath(account);
    if (program == QLatin1String("plasma-discover") && running) ensureFlathub({});
    if (program == QLatin1String("flatpak") || program == QLatin1String("plasma-discover")) {
        expanded.prepend(QStringLiteral("--exit-with-session"));
        expanded.prepend(QStringLiteral("dbus-launch"));
    }
    command << QStringLiteral("--") << expanded;
    QProcess process; process.setProgram(QStringLiteral("lxc-attach")); process.setArguments(command); process.setProcessChannelMode(QProcess::ForwardedChannels);
    process.start(); if (!process.waitForStarted()) fail(process.errorString()); process.waitForFinished(-1); return process.exitCode();
}

} // namespace VShell
