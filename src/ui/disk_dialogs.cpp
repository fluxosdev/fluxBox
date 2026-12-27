#include "disk_dialogs.h"

#include "config_file.h"

#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QLabel>
#include <QLocale>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>

namespace {

// Asks where to save and writes the image. The file dialog already confirmed
// any overwrite, so an existing file is replaced.
QString saveNewImage(QWidget *parent, const QString &title, const fb::DiskGeometry &geometry)
{
    const QString file = QFileDialog::getSaveFileName(parent, title, {}, QObject::tr("Disk images (*.img)"));
    if (file.isEmpty())
        return {};
    if (QFile::exists(file) && !QFile::remove(file)) {
        QMessageBox::warning(parent, title, QObject::tr("The existing file cannot be replaced. "
                                                        "It may be in use by the running machine."));
        return {};
    }
    std::string error;
    if (!fb::DiskImage::create(toPath(file), geometry, error)) {
        QMessageBox::warning(parent, title, QString::fromStdString(error));
        return {};
    }
    return file;
}

} // namespace

QString createFloppyImage(QWidget *parent)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(QObject::tr("New Floppy Image"));
    auto *form = new QFormLayout(&dialog);
    auto *format = new QComboBox;
    const fb::DiskGeometry formats[] = {{40, 2, 9}, {40, 2, 8}, {40, 1, 9}, {40, 1, 8}};
    for (const fb::DiskGeometry &g : formats)
        format->addItem(QObject::tr("%1 KB (%2, %3 sectors per track)")
                            .arg(g.bytes() / 1024)
                            .arg(g.heads == 2 ? QObject::tr("double-sided") : QObject::tr("single-sided"))
                            .arg(g.sectors));
    form->addRow(QObject::tr("Format:"), format);
    auto *note = new QLabel(QObject::tr("The disk is blank. Use FORMAT in DOS before storing files on it."));
    note->setWordWrap(true);
    form->addRow(note);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(QObject::tr("Create..."));
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    form->addRow(buttons);
    if (dialog.exec() != QDialog::Accepted)
        return {};
    return saveNewImage(parent, dialog.windowTitle(), formats[format->currentIndex()]);
}

QString createHardDiskImage(QWidget *parent, fb::DiskGeometry *geometry)
{
    struct Preset { const char *name; int cylinders, heads; };
    static const Preset presets[] = {
        {QT_TR_NOOP("10 MB - IBM PC/XT original"), 306, 4},
        {QT_TR_NOOP("20 MB - 612 cylinders"), 612, 4},
        {QT_TR_NOOP("20 MB - 615 cylinders"), 615, 4},
        {QT_TR_NOOP("20 MB - 8 heads"), 306, 8},
        {QT_TR_NOOP("32 MB - largest single DOS 2/3 partition"), 940, 4},
        {QT_TR_NOOP("Custom"), 0, 0},
    };

    QDialog dialog(parent);
    dialog.setWindowTitle(QObject::tr("New Hard Disk Image"));
    auto *form = new QFormLayout(&dialog);
    auto *preset = new QComboBox;
    for (const Preset &p : presets)
        preset->addItem(QObject::tr(p.name));
    auto *cylinders = new QSpinBox;
    cylinders->setRange(16, 1024);
    auto *heads = new QSpinBox;
    heads->setRange(1, 16);
    auto *size = new QLabel;
    form->addRow(QObject::tr("Drive:"), preset);
    form->addRow(QObject::tr("Cylinders:"), cylinders);
    form->addRow(QObject::tr("Heads:"), heads);
    form->addRow(QObject::tr("Size:"), size);
    auto *note = new QLabel(QObject::tr("All drives have 17 sectors per track. The disk is blank: "
                                        "run FDISK and FORMAT in DOS to use it."));
    note->setWordWrap(true);
    form->addRow(note);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(QObject::tr("Create..."));
    form->addRow(buttons);

    auto chosen = [&] { return fb::DiskGeometry{cylinders->value(), heads->value(), 17}; };
    auto updateSize = [&] {
        size->setText(QObject::tr("%1 MB").arg(QLocale().toString(double(chosen().bytes()) / 1e6, 'f', 1)));
    };
    auto applyPreset = [&] {
        const Preset &p = presets[preset->currentIndex()];
        const bool custom = p.cylinders == 0;
        if (!custom) {
            cylinders->setValue(p.cylinders);
            heads->setValue(p.heads);
        }
        cylinders->setEnabled(custom);
        heads->setEnabled(custom);
    };
    QObject::connect(preset, &QComboBox::currentIndexChanged, &dialog, applyPreset);
    QObject::connect(cylinders, &QSpinBox::valueChanged, &dialog, updateSize);
    QObject::connect(heads, &QSpinBox::valueChanged, &dialog, updateSize);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    applyPreset();
    updateSize();

    if (dialog.exec() != QDialog::Accepted)
        return {};
    const fb::DiskGeometry g = chosen();
    const QString file = saveNewImage(parent, dialog.windowTitle(), g);
    if (!file.isEmpty() && geometry)
        *geometry = g;
    return file;
}
