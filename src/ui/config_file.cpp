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
                                    {"writeProtect", f.writeProtect}});
    QJsonArray hardDisks;
    for (const fb::HardDiskConfig &d : m.hardDisks)
        hardDisks.append(QJsonObject{{"image", storedPath(d.image, base)},
                                     {"cylinders", d.cylinders},
                                     {"heads", d.heads}});
    const QJsonObject root{
        {"fluxBoxConfig", kFormatVersion},
        {"machine", m.machine == fb::MachineType::Pc5150 ? "pc" : m.machine == fb::MachineType::Xt5160 ? "xt" : "xt-clone"},
        {"bios", fb::biosInfo(m.bios).key},
        {"customBios", storedPath(m.customBios, base)},
        {"ramKb", m.ramKb},
        {"video", m.video == fb::VideoType::Mda ? "mda" : "cga"},
        {"floppyDrives", m.floppyDrives},
        {"floppies", floppies},
        {"hardDisks", hardDisks},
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
    if (machine != "pc" && machine != "xt" && machine != "xt-clone") {
        error = QStringLiteral("Unknown machine \"%1\".").arg(machine);
        return false;
    }
    m.machine = machine == "pc"   ? fb::MachineType::Pc5150
                : machine == "xt" ? fb::MachineType::Xt5160
                                  : fb::MachineType::XtClone;

    const QString video = root["video"].toString();
    if (video != "mda" && video != "cga") {
        error = QStringLiteral("Unknown display adapter \"%1\".").arg(video);
        return false;
    }
    m.video = video == "mda" ? fb::VideoType::Mda : fb::VideoType::Cga;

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
    m.ramKb = root["ramKb"].toInt(m.ramKb);
    m.floppyDrives = root["floppyDrives"].toInt(m.floppyDrives);
    m.romDirectory = resolvedPath(root["romDirectory"], base);

    const QJsonArray floppies = root["floppies"].toArray();
    for (qsizetype i = 0; i < qsizetype(m.floppies.size()) && i < floppies.size(); ++i) {
        const QJsonObject f = floppies[i].toObject();
        m.floppies[size_t(i)] = {resolvedPath(f["image"], base), f["writeProtect"].toBool()};
    }
    const QJsonArray hardDisks = root["hardDisks"].toArray();
    for (qsizetype i = 0; i < qsizetype(m.hardDisks.size()) && i < hardDisks.size(); ++i) {
        const QJsonObject d = hardDisks[i].toObject();
        m.hardDisks[size_t(i)] = {resolvedPath(d["image"], base), d["cylinders"].toInt(), d["heads"].toInt()};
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
