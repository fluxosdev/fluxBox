// Decides which folders to search for IBM ROM images.
#pragma once

#include "core/roms.h"

#include <QString>
#include <QStringList>

// The configured folder if there is one, otherwise the default locations.
QStringList romSearchFolders(const std::filesystem::path &configured);

// Where users are told to put ROMs; created on demand.
QString userRomFolder();

// Loads and selects ROMs for `config`. Folder contents are cached; pass
// `rescan` to pick up files added since.
fb::SystemRoms findRoms(const fb::MachineConfig &config, bool rescan = false);
