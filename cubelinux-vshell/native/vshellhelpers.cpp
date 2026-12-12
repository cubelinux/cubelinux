#include "vshellbackend.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QTextStream>

#include <algorithm>
#include <limits>
#include <pwd.h>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace VShell {
namespace {
constexpr qint64 IdRangeSize = 65536;
constexpr qint64 IdRangeMinimum = 100000;
constexpr qint64 IdRangeLimit = 600100000;
constexpr qsizetype MaxRequestBytes = 1024 * 1024;
constexpr int MaxLaunchers = 2048;
constexpr int MaxMimeTypes = 128;
constexpr int MaxCategories = 128;
constexpr auto ApplicationsDir = "/usr/local/share/applications/cubelinux";
constexpr auto LegacyApplicationsDir = "/usr/local/share/applications";
constexpr auto ApplicationsBackingDir = "/var/lib/cubelinux-vshell/applications";
constexpr auto LauncherPrefix = "org.cubelinux.VShell.Fedora";
constexpr auto LauncherMarker = "X-CubeLinux-VShell-HostLauncher=true";

struct Account { uid_t uid{}; gid_t gid{}; QString name; QString home; };
struct Range { qint64 start = 0; qint64 count = 0; };

[[noreturn]] void error(const QString &message) { throw std::runtime_error(message.toUtf8().constData()); }

Account accountByUid(uid_t uid)
{
    const passwd *entry = ::getpwuid(uid);
    if (!entry) error(QObject::tr("Could not find the desktop user account."));
    static const QRegularExpression validName(QStringLiteral("^[a-z_][a-z0-9_-]*$"));
    const QString name = QString::fromLocal8Bit(entry->pw_name);
    const QString home = QString::fromLocal8Bit(entry->pw_dir);
    if (uid == 0 || !validName.match(name).hasMatch()) error(QObject::tr("Run Virtual Shell from a normal desktop account."));
    if (home.isEmpty() || !QFileInfo(home).isDir()) error(QObject::tr("Your home folder could not be found."));
    return {entry->pw_uid, entry->pw_gid, name, home};
}

QList<Range> rangesFor(const QString &path, const Account &account)
{
    QList<Range> result;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return result;
    QTextStream stream(&file);
    while (!stream.atEnd()) {
        const QStringList fields = stream.readLine().split(QLatin1Char(':'));
        if (fields.size() != 3 || (fields[0] != account.name && fields[0] != QString::number(account.uid))) continue;
        bool startOk = false, countOk = false;
        const qint64 start = fields[1].toLongLong(&startOk);
        const qint64 count = fields[2].toLongLong(&countOk);
        if (startOk && countOk && count >= IdRangeSize) result.append({start, count});
    }
    return result;
}

bool hasUsableRange(const QString &path, const Account &account, quint64 identity)
{
    for (const Range &range : rangesFor(path, account))
        if (identity < static_cast<quint64>(range.start) || identity >= static_cast<quint64>(range.start + range.count)) return true;
    return false;
}

qint64 findFreeRange(const QString &path, quint64 identity)
{
    QList<QPair<qint64, qint64>> occupied;
    QFile file(path);
    if (file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QTextStream stream(&file);
        while (!stream.atEnd()) {
            const QStringList fields = stream.readLine().split(QLatin1Char(':'));
            if (fields.size() != 3) continue;
            bool startOk = false, countOk = false;
            const qint64 start = fields[1].toLongLong(&startOk);
            const qint64 count = fields[2].toLongLong(&countOk);
            if (startOk && countOk && start >= 0 && count > 0 && start <= std::numeric_limits<qint64>::max() - count)
                occupied.append({start, start + count});
        }
    }
    std::sort(occupied.begin(), occupied.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    qint64 candidate = IdRangeMinimum;
    for (const auto &range : occupied) {
        if (candidate + IdRangeSize <= range.first && !(candidate <= static_cast<qint64>(identity) && static_cast<qint64>(identity) < candidate + IdRangeSize))
            return candidate;
        if (candidate < range.second) candidate = ((range.second + IdRangeSize - 1) / IdRangeSize) * IdRangeSize;
    }
    if (candidate <= static_cast<qint64>(identity) && static_cast<qint64>(identity) < candidate + IdRangeSize) candidate += IdRangeSize;
    if (candidate + IdRangeSize <= IdRangeLimit) return candidate;
    error(QObject::tr("No free subordinate user/group ID range is available."));
}

void ensureIdRanges(const Account &account)
{
    QStringList args;
    if (!hasUsableRange(QStringLiteral("/etc/subuid"), account, account.uid)) {
        const qint64 start = findFreeRange(QStringLiteral("/etc/subuid"), account.uid);
        args << QStringLiteral("--add-subuids") << QStringLiteral("%1-%2").arg(start).arg(start + IdRangeSize - 1);
    }
    if (!hasUsableRange(QStringLiteral("/etc/subgid"), account, account.gid)) {
        const qint64 start = findFreeRange(QStringLiteral("/etc/subgid"), account.gid);
        args << QStringLiteral("--add-subgids") << QStringLiteral("%1-%2").arg(start).arg(start + IdRangeSize - 1);
    }
    if (!args.isEmpty()) {
        args << account.name;
        QProcess process;
        process.setProgram(QStringLiteral("/usr/sbin/usermod"));
        process.setArguments(args);
        process.setProcessChannelMode(QProcess::MergedChannels);
        process.start();
        const bool started = process.waitForStarted(10000);
        const bool finished = started && process.waitForFinished(-1);
        const QByteArray output = process.readAll();
        if (!started || !finished || process.exitCode() != 0)
            error(output.trimmed().isEmpty() ? QObject::tr("Could not allocate LXC user ID ranges.") : QString::fromUtf8(output).trimmed());
    }
    if (!hasUsableRange(QStringLiteral("/etc/subuid"), account, account.uid)) error(QObject::tr("Could not verify the subordinate user ID range."));
    if (!hasUsableRange(QStringLiteral("/etc/subgid"), account, account.gid)) error(QObject::tr("Could not verify the subordinate group ID range."));
}

QByteArray fileContents(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    return file.readAll();
}

bool secureDirectory(const QString &path)
{
    struct stat st{};
    const QByteArray encoded = QFile::encodeName(path);
    return ::lstat(encoded.constData(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == 0 && !(st.st_mode & 022);
}

void verifyApplicationDirectories()
{
    const QStringList paths{QStringLiteral("/usr/local"), QStringLiteral("/usr/local/share"),
        QStringLiteral("/usr/local/share/applications"), QString::fromLatin1(ApplicationsDir),
        QStringLiteral("/var"), QStringLiteral("/var/lib"), QStringLiteral("/var/lib/cubelinux-vshell"),
        QString::fromLatin1(ApplicationsBackingDir)};
    for (const QString &path : paths)
        if (!secureDirectory(path)) error(QObject::tr("The application directory is missing or is not safely owned: %1").arg(path));
    struct stat published{}, backing{};
    if (::stat(ApplicationsDir, &published) != 0 || ::stat(ApplicationsBackingDir, &backing) != 0 ||
        published.st_dev != backing.st_dev || published.st_ino != backing.st_ino)
        error(QObject::tr("The writable VShell application directory mount is not active."));
}

QString validateRootfs(const QJsonValue &value, const Account &account)
{
    if (!value.isString() || value.toString().isEmpty() || value.toString().size() > 4096 || !QDir::isAbsolutePath(value.toString()))
        error(QObject::tr("The Fedora root filesystem path is invalid."));
    const QString rootfs = QFileInfo(value.toString()).canonicalFilePath();
    const QString home = QFileInfo(account.home).canonicalFilePath();
    const QStringList parts = rootfs.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    const QStringList suffix{QStringLiteral("vshell"), QStringLiteral("containers"), QStringLiteral("vshell"), QStringLiteral("rootfs")};
    if (rootfs.isEmpty() || home.isEmpty() || !rootfs.startsWith(home + QLatin1Char('/')) ||
        parts.size() < suffix.size() || parts.mid(parts.size() - suffix.size()) != suffix || !QFileInfo(rootfs).isDir())
        error(QObject::tr("The Fedora root filesystem must be inside the VShell container location."));
    return rootfs;
}

QString validateDesktopPath(const QJsonValue &value, const Account &account)
{
    if (!value.isString() || value.toString().isEmpty() || value.toString().size() > 4096)
        error(QObject::tr("A Fedora application path is invalid."));
    const QString path = value.toString();
    if (path.startsWith(QLatin1Char('/')) || path.contains(QLatin1Char('\\')) || !path.endsWith(QStringLiteral(".desktop")))
        error(QObject::tr("A Fedora application path must stay inside its application directory."));
    const QStringList components = path.split(QLatin1Char('/'));
    for (const QString &part : components)
        if (part.isEmpty() || part == QLatin1String(".") || part == QLatin1String("..")) error(QObject::tr("A Fedora application path must stay inside its application directory."));
    const QStringList prefixes{QStringLiteral("usr/share/applications/"), QStringLiteral("usr/local/share/applications/"),
        QStringLiteral("var/lib/flatpak/exports/share/applications/"),
        QStringLiteral("home/%1/.local/share/flatpak/exports/share/applications/").arg(account.name)};
    for (const QString &prefix : prefixes) if (path.startsWith(prefix)) return path;
    error(QObject::tr("Only Fedora or the current user's Flatpak desktop entries can be published."));
}

QMap<QString, QString> desktopEntry(const QString &path)
{
    QMap<QString, QString> values;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text) || file.size() > MaxRequestBytes) return values;
    QTextStream stream(&file);
    bool inEntry = false;
    while (!stream.atEnd()) {
        const QString line = stream.readLine().trimmed();
        if (line.startsWith(QLatin1Char('[')) && line.endsWith(QLatin1Char(']'))) { inEntry = line == QLatin1String("[Desktop Entry]"); continue; }
        if (!inEntry || line.startsWith(QLatin1Char('#'))) continue;
        const qsizetype equal = line.indexOf(QLatin1Char('='));
        if (equal > 0) values.insert(line.left(equal), line.mid(equal + 1));
    }
    return values;
}

QString safeName(QString name)
{
    name = name.trimmed();
    if (name.isEmpty() || name.size() > 256) error(QObject::tr("A Fedora application has an invalid display name."));
    for (const QChar c : name) if (c.category() == QChar::Other_Control) error(QObject::tr("A Fedora application has an invalid display name."));
    return name;
}

QStringList safeList(const QString &raw, const QRegularExpression &regex, int limit, bool lowercase)
{
    QStringList out;
    QSet<QString> seen;
    if (raw.toUtf8().size() > 32768) return out;
    for (QString entry : raw.split(QLatin1Char(';'))) {
        entry = entry.trimmed();
        if (lowercase) entry = entry.toLower();
        if (entry.isEmpty() || entry.size() > 255 || !regex.match(entry).hasMatch() || seen.contains(entry)) continue;
        seen.insert(entry);
        out.append(entry);
        if (out.size() >= limit) break;
    }
    return out;
}

QStringList safeCategories(const QString &raw)
{
    const QSet<QString> main{QStringLiteral("AudioVideo"), QStringLiteral("Development"), QStringLiteral("Education"),
        QStringLiteral("Game"), QStringLiteral("Graphics"), QStringLiteral("HealthFitness"), QStringLiteral("Network"),
        QStringLiteral("Office"), QStringLiteral("Science"), QStringLiteral("Settings"), QStringLiteral("System"), QStringLiteral("Utility")};
    QStringList categories = safeList(raw, QRegularExpression(QStringLiteral("^[A-Za-z0-9-]{1,64}$")), MaxCategories, false);
    if (std::none_of(categories.cbegin(), categories.cend(), [&main](const QString &value) { return main.contains(value); })) categories.prepend(QStringLiteral("Utility"));
    return categories;
}

QString escapeDesktopValue(QString value)
{
    value.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
    value.replace(QLatin1Char('\t'), QStringLiteral("\\t"));
    value.replace(QLatin1Char('\r'), QStringLiteral("\\r"));
    value.replace(QLatin1Char('\n'), QStringLiteral("\\n"));
    return value;
}

QString escapeExec(QString value)
{
    value.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
    value.replace(QLatin1Char('"'), QStringLiteral("\\\""));
    value.replace(QLatin1Char('$'), QStringLiteral("\\$"));
    value.replace(QLatin1Char('`'), QStringLiteral("\\`"));
    value.replace(QLatin1Char('%'), QStringLiteral("%%"));
    return value;
}

QPair<QString, QString> launcherFor(uid_t uid, const Account &account, const QString &rootfs, const QJsonValue &itemValue)
{
    if (!itemValue.isObject()) error(QObject::tr("The launcher request has an invalid entry."));
    const QJsonObject item = itemValue.toObject();
    if (item.size() != 3 || !item.contains(QStringLiteral("path")) || !item.contains(QStringLiteral("has_icon")) ||
        !item.contains(QStringLiteral("name")) || !item.value(QStringLiteral("has_icon")).isBool())
        error(QObject::tr("The launcher request has an invalid entry."));
    const QString relative = validateDesktopPath(item.value(QStringLiteral("path")), account);
    const QString homeFlatpakPrefix = QStringLiteral("home/%1/" ).arg(account.name);
    const bool userFlatpak = relative.startsWith(homeFlatpakPrefix);
    const QString allowedRoot = userFlatpak ? QFileInfo(account.home).canonicalFilePath() : rootfs;
    const QString candidate = userFlatpak
        ? QDir(allowedRoot).filePath(relative.mid(homeFlatpakPrefix.size()))
        : QDir(rootfs).filePath(relative);
    const QString source = QFileInfo(candidate).canonicalFilePath();
    if (source.isEmpty() || !(source == allowedRoot || source.startsWith(allowedRoot + QLatin1Char('/'))) || !QFileInfo(source).isFile()) return {};
    const QMap<QString, QString> values = desktopEntry(source);
    if (values.value(QStringLiteral("Type")) != QLatin1String("Application") || values.value(QStringLiteral("Exec")).isEmpty() ||
        values.value(QStringLiteral("Hidden")).compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0 ||
        values.value(QStringLiteral("NoDisplay")).compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0) return {};
    QString name;
    try { name = safeName(item.value(QStringLiteral("name")).toString()); } catch (...) { return {}; }
    const QString id = QString::fromLatin1(QCryptographicHash::hash(relative.toUtf8(), QCryptographicHash::Sha256).toHex().left(20));
    const QString filename = QStringLiteral("%1.%2.%3.desktop").arg(QString::fromLatin1(LauncherPrefix)).arg(uid).arg(id);
    const QString icon = item.value(QStringLiteral("has_icon")).toBool() ? QStringLiteral("cubelinux-vshell-fedora-%1").arg(id) : QStringLiteral("applications-other");
    const QStringList mimeTypes = safeList(values.value(QStringLiteral("MimeType")), QRegularExpression(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9!#$&^_.+-]*/[A-Za-z0-9][A-Za-z0-9!#$&^_.+-]*$")), MaxMimeTypes, true);
    const QStringList categories = safeCategories(values.value(QStringLiteral("Categories")));
    QStringList lines{QStringLiteral("[Desktop Entry]"), QStringLiteral("Type=Application"),
        QStringLiteral("Name=%1 (Fedora)").arg(escapeDesktopValue(name)),
        QStringLiteral("Exec=/usr/bin/cubelinux-vshell launch-app \"%1\" %U").arg(escapeExec(relative)),
        QStringLiteral("Icon=%1").arg(icon), QStringLiteral("Categories=%1;").arg(categories.join(QLatin1Char(';')))};
    if (!mimeTypes.isEmpty()) lines.append(QStringLiteral("MimeType=%1;").arg(mimeTypes.join(QLatin1Char(';'))));
    lines << QStringLiteral("Terminal=false") << QStringLiteral("DBusActivatable=false") << QString::fromLatin1(LauncherMarker)
          << QStringLiteral("X-CubeLinux-VShell-OwnerUID=%1").arg(uid);
    return {filename, lines.join(QLatin1Char('\n')) + QLatin1Char('\n')};
}

bool rootOwnedRegular(const QString &path)
{
    struct stat st{};
    const QByteArray encoded = QFile::encodeName(path);
    return ::lstat(encoded.constData(), &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == 0;
}

void publishLauncher(const QString &name, const QString &contents)
{
    const QString path = QDir(QString::fromLatin1(ApplicationsDir)).filePath(name);
    if (rootOwnedRegular(path) && QString::fromUtf8(fileContents(path)) == contents) return;
    QSaveFile file(path);
    const QByteArray data = contents.toUtf8();
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size()) error(QObject::tr("Could not publish a Fedora application launcher: %1").arg(file.errorString()));
    file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadGroup | QFileDevice::ReadOther);
    if (!file.commit()) error(QObject::tr("Could not publish a Fedora application launcher: %1").arg(file.errorString()));
}

void removeStaleLaunchers(uid_t uid, const QSet<QString> &live)
{
    const QString pattern = QStringLiteral("%1.%2.*.desktop").arg(QString::fromLatin1(LauncherPrefix)).arg(uid);
    for (const QString &dirPath : {QString::fromLatin1(ApplicationsDir), QString::fromLatin1(LegacyApplicationsDir)}) {
        const QDir dir(dirPath);
        for (const QString &name : dir.entryList({pattern}, QDir::Files | QDir::NoDotAndDotDot)) {
            if (dirPath == QLatin1String(ApplicationsDir) && live.contains(name)) continue;
            const QString path = dir.filePath(name);
            if (rootOwnedRegular(path) && fileContents(path).contains(LauncherMarker)) QFile::remove(path);
        }
    }
}
}

int runHostSetup(bool fromUserAddHook)
{
    if (::geteuid() != 0) error(QObject::tr("This helper must be started through Polkit."));
    Account account;
    if (fromUserAddHook) {
        const QString username = qEnvironmentVariable("SUBJECT");
        static const QRegularExpression validName(QStringLiteral("^[a-z_][a-z0-9_-]*$"));
        if (!validName.match(username).hasMatch()) error(QObject::tr("useradd did not provide a valid account name to the LXC hook."));
        const QByteArray encoded = username.toLocal8Bit();
        const passwd *entry = ::getpwnam(encoded.constData());
        if (!entry) error(QObject::tr("Could not find the newly created account %1.").arg(username));
        account = {entry->pw_uid, entry->pw_gid, QString::fromLocal8Bit(entry->pw_name), QString::fromLocal8Bit(entry->pw_dir)};
        if (account.uid < 1000) return 0;
    } else {
        bool ok = false;
        const uint callerUid = qEnvironmentVariable("PKEXEC_UID").toUInt(&ok);
        if (!ok || callerUid == 0) error(QObject::tr("Polkit did not provide a valid requesting user."));
        account = accountByUid(static_cast<uid_t>(callerUid));
    }
    ensureIdRanges(account);
    if (!fromUserAddHook) QTextStream(stdout) << QObject::tr("Rootless LXC ID mappings are ready for this user.") << Qt::endl;
    return 0;
}

int runLauncherSync()
{
    if (::geteuid() != 0) error(QObject::tr("This helper must be started through Polkit."));
    bool ok = false;
    const uint uid = qEnvironmentVariable("PKEXEC_UID").toUInt(&ok);
    if (!ok || uid == 0) error(QObject::tr("Polkit did not provide a valid requesting user."));
    const Account account = accountByUid(static_cast<uid_t>(uid));
    QByteArray raw;
    while (raw.size() <= MaxRequestBytes) {
        char buffer[8192];
        const ssize_t count = ::read(STDIN_FILENO, buffer, sizeof(buffer));
        if (count < 0) error(QObject::tr("Could not read the launcher request."));
        if (count == 0) break;
        raw.append(buffer, static_cast<qsizetype>(count));
    }
    if (raw.size() > MaxRequestBytes) error(QObject::tr("The launcher request is too large."));
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) error(QObject::tr("The launcher request is not valid JSON."));
    const QJsonObject request = doc.object();
    if (request.size() != 2 || !request.contains(QStringLiteral("rootfs")) || !request.contains(QStringLiteral("launchers")) || !request.value(QStringLiteral("launchers")).isArray())
        error(QObject::tr("The launcher request has an invalid format."));
    const QJsonArray launchers = request.value(QStringLiteral("launchers")).toArray();
    if (launchers.size() > MaxLaunchers) error(QObject::tr("The launcher request contains too many entries."));
    const QString rootfs = launchers.isEmpty() ? QString() : validateRootfs(request.value(QStringLiteral("rootfs")), account);
    verifyApplicationDirectories();
    QSet<QString> live;
    for (const QJsonValue &entry : launchers) {
        const auto result = launcherFor(account.uid, account, rootfs, entry);
        if (result.first.isEmpty()) continue;
        publishLauncher(result.first, result.second);
        live.insert(result.first);
    }
    removeStaleLaunchers(account.uid, live);
    return 0;
}
}
