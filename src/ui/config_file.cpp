#include "config_file.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

namespace {

constexpr int kFormatVersion = 1;

QString storedPath(const std::filesystem::path &path, const QDir &base)
{
    if (path.empty())
        return {};
    const QString absolute = QFileInfo(fromPath(path)).absoluteFilePath();
    const QString relative = base.relativeFilePath(absolute);
    const bool inside = !relative.startsWith(QLatin1String("..")) && QDir::isRelativePath(relative);
    return inside ? relative : absolute;
}

std::filesystem::path resolvedPath(const QJsonValue &value, const QDir &base)
{
    const QString s = value.toString();
    return s.isEmpty() ? std::filesystem::path() : toPath(QDir::cleanPath(base.absoluteFilePath(s)));
}

// Names used in configuration files, by enumerator.
constexpr const char *kMachines[] = {"pc", "xt", "xt-clone", "at", "286", "386", "486"};
constexpr const char *kVideo[] = {"mda", "cga", "ega", "vga"};
constexpr const char *kFloppyTypes[] = {"", "360K", "1.2M", "720K", "1.44M"};
constexpr const char *kSerial[] = {"none", "open", "mouse", "file"};

template <typename Enum, size_t N>
bool fromName(const QString &name, const char *const (&names)[N], Enum &out)
{
    for (size_t i = 0; i < N; ++i) {
        if (!name.isEmpty() && name == QLatin1String(names[i])) {
            out = Enum(i);
            return true;
        }
    }
    return false;
}

} // namespace

std::filesystem::path toPath(const QString &s)
{
    return std::filesystem::path(s.toStdU16String());
}

QString fromPath(const std::filesystem::path &p)
{
    return QDir::fromNativeSeparators(QString::fromStdU16String(p.u16string()));
}

bool saveConfig(const QString &file, const EmulatorConfig &config, QString &error)
{
    const QDir base = QFileInfo(file).absoluteDir();
    const fb::MachineConfig &m = config.machine;

    QJsonArray floppies;
    for (const fb::FloppyConfig &f : m.floppies)
        floppies.append(QJsonObject{{"image", storedPath(f.image, base)},
                                    {"writeProtect", f.writeProtect},
                                    {"type", kFloppyTypes[int(f.type)]}});
    QJsonArray hardDisks;
    for (const fb::HardDiskConfig &d : m.hardDisks)
        hardDisks.append(QJsonObject{{"image", storedPath(d.image, base)},
                                     {"cylinders", d.cylinders},
                                     {"heads", d.heads},
                                     {"sectors", d.sectors}});
    QJsonObject cdrom;  // empty without a drive
    if (m.cdrom.fitted)
        cdrom = {{"image", storedPath(m.cdrom.image, base)}};
    QJsonArray serial;
    for (const fb::SerialConfig &s : m.serial)
        serial.append(QJsonObject{{"device", kSerial[int(s.type)]}, {"file", storedPath(s.file, base)}});
    QJsonObject sound;  // empty without a card
    if (m.soundBlaster.fitted)
        sound = {{"port", QString::number(m.soundBlaster.port, 16)}, {"irq", m.soundBlaster.irq}};
    QJsonObject network;
    if (m.network.fitted)
        network = {{"port", QString::number(m.network.port, 16)}, {"irq", m.network.irq},
                   {"connected", m.network.connected}};
    const QJsonObject root{
        {"fluxBoxConfig", kFormatVersion},
        {"machine", kMachines[int(m.machine)]},
        {"bios", fb::biosInfo(m.bios).key},
        {"customBios", storedPath(m.customBios, base)},
        {"cpuMhz", m.cpuMhz},
        {"mathCoprocessor", m.fpu},
        {"recompiler", m.recompiler},
        {"ramKb", m.ramKb},
        {"video", kVideo[int(m.video)]},
        {"customVideoBios", storedPath(m.customVideoBios, base)},
        {"floppyDrives", m.floppyDrives},
        {"floppies", floppies},
        {"hardDisks", hardDisks},
        {"cdrom", cdrom},
        {"serial", serial},
        {"ps2Mouse", m.ps2Mouse},
        {"soundBlaster", sound},
        {"networkCard", network},
        {"romDirectory", storedPath(m.romDirectory, base)},
        {"speedPercent", config.speedPercent},
        {"phosphor", config.phosphor},
    };

    QSaveFile out(file);  // atomic: a failed save never damages the old file
    if (!out.open(QIODevice::WriteOnly) || out.write(QJsonDocument(root).toJson()) < 0
        || !out.commit()) {
        error = out.errorString();
        return false;
    }
    return true;
}

bool loadConfig(const QString &file, EmulatorConfig &out, QString &error)
{
    QFile in(file);
    if (!in.open(QIODevice::ReadOnly)) {
        error = in.errorString();
        return false;
    }
    QJsonParseError parse;
    const QJsonDocument document = QJsonDocument::fromJson(in.readAll(), &parse);
    if (parse.error != QJsonParseError::NoError) {
        error = QStringLiteral("Not valid JSON: %1 (at byte %2)").arg(parse.errorString()).arg(parse.offset);
        return false;
    }
    const QJsonObject root = document.object();
    const int version = root["fluxBoxConfig"].toInt();
    if (version < 1) {
        error = QStringLiteral("This is not a fluxBox configuration.");
        return false;
    }
    if (version > kFormatVersion) {
        error = QStringLiteral("This configuration was written by a newer version of fluxBox.");
        return false;
    }

    const QDir base = QFileInfo(file).absoluteDir();
    EmulatorConfig c;
    fb::MachineConfig &m = c.machine;

    const QString machine = root["machine"].toString();
    if (!fromName(machine, kMachines, m.machine)) {
        error = QStringLiteral("Unknown machine \"%1\".").arg(machine);
        return false;
    }

    const QString video = root["video"].toString();
    if (!fromName(video, kVideo, m.video)) {
        error = QStringLiteral("Unknown display adapter \"%1\".").arg(video);
        return false;
    }

    m.bios = fb::defaultBios(m.machine);
    if (const QString key = root["bios"].toString(); !key.isEmpty()) {
        bool known = false;
        for (const fb::BiosInfo &b : fb::biosList()) {
            if (key == QLatin1String(b.key)) {
                m.bios = b.version;
                known = true;
            }
        }
        if (!known) {
            error = QStringLiteral("Unknown BIOS \"%1\".").arg(key);
            return false;
        }
    }
    m.customBios = resolvedPath(root["customBios"], base);
    m.customVideoBios = resolvedPath(root["customVideoBios"], base);
    m.cpuMhz = root["cpuMhz"].toInt();
    m.fpu = root["mathCoprocessor"].toBool();
    m.recompiler = root["recompiler"].toBool();
    m.ramKb = root["ramKb"].toInt(m.ramKb);
    m.floppyDrives = root["floppyDrives"].toInt(m.floppyDrives);
    m.romDirectory = resolvedPath(root["romDirectory"], base);

    const QJsonArray floppies = root["floppies"].toArray();
    for (qsizetype i = 0; i < qsizetype(m.floppies.size()) && i < floppies.size(); ++i) {
        const QJsonObject f = floppies[i].toObject();
        fb::FloppyConfig &floppy = m.floppies[size_t(i)];
        floppy.image = resolvedPath(f["image"], base);
        floppy.writeProtect = f["writeProtect"].toBool();
        if (const QString type = f["type"].toString(); !type.isEmpty() && !fromName(type, kFloppyTypes, floppy.type)) {
            error = QStringLiteral("Unknown floppy drive type \"%1\".").arg(type);
            return false;
        }
    }
    const QJsonArray hardDisks = root["hardDisks"].toArray();
    for (qsizetype i = 0; i < qsizetype(m.hardDisks.size()) && i < hardDisks.size(); ++i) {
        const QJsonObject d = hardDisks[i].toObject();
        m.hardDisks[size_t(i)] = {resolvedPath(d["image"], base), d["cylinders"].toInt(), d["heads"].toInt(),
                                 d["sectors"].toInt()};
    }
    if (const QJsonObject cdrom = root["cdrom"].toObject(); !cdrom.isEmpty())
        m.cdrom = {true, resolvedPath(cdrom["image"], base)};
    const QJsonArray serial = root["serial"].toArray();
    for (qsizetype i = 0; i < qsizetype(m.serial.size()) && i < serial.size(); ++i) {
        const QJsonObject s = serial[i].toObject();
        fb::SerialConfig &port = m.serial[size_t(i)];
        if (!fromName(s["device"].toString("none"), kSerial, port.type)) {
            error = QStringLiteral("Unknown serial device \"%1\".").arg(s["device"].toString());
            return false;
        }
        port.file = resolvedPath(s["file"], base);
    }

    m.ps2Mouse = root["ps2Mouse"].toBool();
    if (const QJsonObject sound = root["soundBlaster"].toObject(); !sound.isEmpty()) {
        m.soundBlaster.fitted = true;
        m.soundBlaster.port = sound["port"].toString("220").toInt(nullptr, 16);
        m.soundBlaster.irq = sound["irq"].toInt(m.soundBlaster.irq);
    }
    if (const QJsonObject network = root["networkCard"].toObject(); !network.isEmpty()) {
        m.network.fitted = true;
        m.network.port = network["port"].toString("300").toInt(nullptr, 16);
        m.network.irq = network["irq"].toInt(m.network.irq);
        m.network.connected = network["connected"].toBool(true);
    }

    c.speedPercent = qBound(0, root["speedPercent"].toInt(100), 1000);
    if (const QString p = root["phosphor"].toString(); p == "amber" || p == "white")
        c.phosphor = p;

    for (const fb::ConfigIssue &issue : fb::validate(m)) {
        if (issue.fatal) {
            error = QString::fromStdString(issue.message);
            return false;
        }
    }
    out = c;
    return true;
}
