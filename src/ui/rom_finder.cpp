#include "rom_finder.h"

#include "config_file.h"
#include "portable.h"

#include <QCoreApplication>
#include <QDir>
#include <QStandardPaths>

#include <map>

QString userRomFolder()
{
    if (isPortable())
        return QCoreApplication::applicationDirPath() + "/roms";
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/roms";
}

QStringList romSearchFolders(const std::filesystem::path &configured)
{
    // The open-source BIOSes come with fluxBox, so they are found wherever the
    // user's own ROMs are.
    const QString program = QCoreApplication::applicationDirPath();
    QStringList bundled;
    for (const char *name : {"glabios", "atlas286", "seabios"})
        bundled << program + "/" + name << program + "/../share/fluxbox/" + name;
    if (!configured.empty())
        return QStringList{fromPath(configured)} + bundled;
    QStringList folders = bundled;
    folders << program + "/roms";
    if (!isPortable())
        folders << userRomFolder();
    // An existing 86Box ROM set contains everything needed under other names.
#ifdef Q_OS_WIN
    for (const char *variable : {"ProgramFiles", "LOCALAPPDATA"})
        if (const QString base = qEnvironmentVariable(variable); !base.isEmpty())
            folders << QDir::fromNativeSeparators(base) + "/86Box/roms";
#else
    folders << QDir::homePath() + "/.local/share/86Box/roms" << "/usr/share/86Box/roms";
#endif
    return folders;
}

fb::SystemRoms findRoms(const fb::MachineConfig &config, bool rescan)
{
    static std::map<QString, fb::RomLibrary> cache;
    const QStringList folders = romSearchFolders(config.romDirectory);
    const QString key = folders.join('\n');
    if (rescan)
        cache.erase(key);
    auto it = cache.find(key);
    if (it == cache.end()) {
        fb::RomLibrary library;
        for (const QString &folder : folders)
            library.scan(toPath(folder));
        it = cache.emplace(key, std::move(library)).first;
    }
    return fb::selectRoms(it->second, config);
}
