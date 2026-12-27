// Portable mode: a file called portable.txt beside the program keeps everything
// fluxBox writes (settings, ROM folder) in that folder.
#pragma once

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QString>

inline bool isPortable()
{
    return QFile::exists(QCoreApplication::applicationDirPath() + "/portable.txt");
}

// Remembered file names are stored relative to the program when it is portable,
// so they survive a change of drive letter or folder.
inline QString toRemembered(const QString &file)
{
    return isPortable() ? QDir(QCoreApplication::applicationDirPath()).relativeFilePath(file) : file;
}

inline QString fromRemembered(const QString &file)
{
    if (file.isEmpty() || !isPortable())
        return file;
    return QDir::cleanPath(QDir(QCoreApplication::applicationDirPath()).absoluteFilePath(file));
}
