#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTextStream>

#include <cstdio>
#include <sys/types.h>
#include <unistd.h>

#include "kioskdesktopfile_p.h"

namespace
{
int failures = 0;

void expect(bool condition, const QString &description)
{
    QTextStream stream(condition ? stdout : stderr);
    stream << (condition ? "PASS: " : "FAIL: ") << description << Qt::endl;
    if (!condition) {
        ++failures;
    }
}

bool makeDesktopFile(const QString &path, QFile::Permissions permissions = QFileDevice::ReadOwner
                                                           | QFileDevice::WriteOwner
                                                           | QFileDevice::ReadGroup
                                                           | QFileDevice::ReadOther)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        return false;
    }
    file.write("[Desktop Entry]\nType=Application\nName=KIO policy test\nExec=/usr/bin/true\n");
    file.close();
    return file.setPermissions(permissions);
}
}

int main(int argc, char **argv)
{
    qputenv("XDG_DATA_DIRS", QByteArrayLiteral("/usr/local/share:/usr/share"));
    const QString applicationsBase = QStringLiteral("/usr/local/share/applications");
    if (!QDir().mkpath(applicationsBase)) {
        QTextStream(stderr) << "FAIL: could not create the system applications directory" << Qt::endl;
        return 1;
    }

    QTemporaryDir temporary(QDir(applicationsBase).filePath(QStringLiteral("cubelinux-kio-policy-XXXXXX")));
    QTemporaryDir outsideTemporary(QStringLiteral("/var/lib/cubelinux-kio-policy-outside-XXXXXX"));
    if (!temporary.isValid() || !outsideTemporary.isValid()) {
        QTextStream(stderr) << "FAIL: could not create a protected test directory" << Qt::endl;
        return 1;
    }

    const QString root = temporary.path();
    const QString applications = root;
    const QString outside = outsideTemporary.path();
    QCoreApplication application(argc, argv);

    const QString trusted = QDir(applications).filePath(QStringLiteral("trusted.desktop"));
    expect(makeDesktopFile(trusted), QStringLiteral("root-owned, read-only-to-others system entry is trusted"));
    const bool trustedEntryAccepted = KIO::detail::isTrustedSystemApplicationEntry(trusted);
    if (!trustedEntryAccepted) {
        QTextStream stream(stderr);
        stream << "ApplicationsLocation paths:" << Qt::endl;
        for (const QString &location : QStandardPaths::standardLocations(QStandardPaths::ApplicationsLocation)) {
            stream << "  " << QFileInfo(location).canonicalFilePath() << Qt::endl;
        }
    }
    expect(trustedEntryAccepted, QStringLiteral("trusted system entry is accepted"));

    const QString outsideEntry = QDir(outside).filePath(QStringLiteral("outside.desktop"));
    expect(makeDesktopFile(outsideEntry), QStringLiteral("outside fixture is created"));
    expect(!KIO::detail::isTrustedSystemApplicationEntry(outsideEntry), QStringLiteral("entry outside application locations is rejected"));

    const QString wrongExtension = QDir(applications).filePath(QStringLiteral("not-a-desktop.txt"));
    expect(makeDesktopFile(wrongExtension), QStringLiteral("wrong-extension fixture is created"));
    expect(!KIO::detail::isTrustedSystemApplicationEntry(wrongExtension), QStringLiteral("non-desktop file is rejected"));

    const QString writableFile = QDir(applications).filePath(QStringLiteral("group-writable.desktop"));
    expect(makeDesktopFile(writableFile, QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                           | QFileDevice::ReadGroup | QFileDevice::WriteGroup
                                           | QFileDevice::ReadOther),
           QStringLiteral("group-writable fixture is created"));
    expect(!KIO::detail::isTrustedSystemApplicationEntry(writableFile), QStringLiteral("group-writable entry is rejected"));

    const QString worldWritableFile = QDir(applications).filePath(QStringLiteral("world-writable.desktop"));
    expect(makeDesktopFile(worldWritableFile, QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                                 | QFileDevice::ReadGroup | QFileDevice::ReadOther
                                                 | QFileDevice::WriteOther),
           QStringLiteral("world-writable fixture is created"));
    expect(!KIO::detail::isTrustedSystemApplicationEntry(worldWritableFile), QStringLiteral("world-writable entry is rejected"));

    const QString userOwned = QDir(applications).filePath(QStringLiteral("user-owned.desktop"));
    bool userOwnedFixtureReady = makeDesktopFile(userOwned);
    if (userOwnedFixtureReady) {
        userOwnedFixtureReady = ::chown(userOwned.toLocal8Bit().constData(), 65534, 65534) == 0;
    }
    expect(userOwnedFixtureReady, QStringLiteral("user-owned fixture is created"));
    if (userOwnedFixtureReady) {
        expect(!KIO::detail::isTrustedSystemApplicationEntry(userOwned), QStringLiteral("non-root-owned entry is rejected"));
        ::chown(userOwned.toLocal8Bit().constData(), 0, 0);
    }

    const QString writableDirectory = QDir(applications).filePath(QStringLiteral("writable-parent"));
    const QString childDirectory = QDir(writableDirectory).filePath(QStringLiteral("nested"));
    const QString writableParentEntry = QDir(childDirectory).filePath(QStringLiteral("entry.desktop"));
    bool writableParentFixtureReady = QDir().mkpath(childDirectory)
        && QFile::setPermissions(writableDirectory, QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                                       | QFileDevice::ExeOwner | QFileDevice::ReadGroup
                                                       | QFileDevice::WriteGroup | QFileDevice::ExeGroup
                                                       | QFileDevice::ReadOther | QFileDevice::ExeOther)
        && makeDesktopFile(writableParentEntry);
    expect(writableParentFixtureReady, QStringLiteral("writable-parent fixture is created"));
    if (writableParentFixtureReady) {
        expect(!KIO::detail::isTrustedSystemApplicationEntry(writableParentEntry), QStringLiteral("entry under writable ancestor is rejected"));
    }

    const QString symlinkEntry = QDir(applications).filePath(QStringLiteral("linked.desktop"));
    const bool symlinkFixtureReady = QFile::link(outsideEntry, symlinkEntry);
    expect(symlinkFixtureReady, QStringLiteral("symlink fixture is created"));
    if (symlinkFixtureReady) {
        expect(!KIO::detail::isTrustedSystemApplicationEntry(symlinkEntry), QStringLiteral("symlink to an outside entry is rejected"));
    }

    return failures == 0 ? 0 : 1;
}
