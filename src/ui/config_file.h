// Loading and saving machine configurations as JSON (.fluxbox) files.
#pragma once

#include "core/config.h"

#include <QString>

// What a .fluxbox file holds: the machine plus how to present it.
struct EmulatorConfig {
    fb::MachineConfig machine;
    int speedPercent = 100;      // 0 = as fast as possible
    QString phosphor = QStringLiteral("green");  // MDA monitor: green, amber, white
};

std::filesystem::path toPath(const QString &s);
QString fromPath(const std::filesystem::path &p);

// Disk and ROM paths inside the file are stored relative to it when they are
// in the same directory tree, so a folder with a config and its images can move.
bool loadConfig(const QString &file, EmulatorConfig &out, QString &error);
bool saveConfig(const QString &file, const EmulatorConfig &config, QString &error);
