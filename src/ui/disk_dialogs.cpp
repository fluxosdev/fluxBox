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
    struct Format { fb::DiskGeometry geometry; const char *name; };
    static const Format formats[] = {
        {{80, 2, 18}, QT_TR_NOOP("1.44 MB (3.5-inch, high density)")},
        {{80, 2, 9}, QT_TR_NOOP("720 KB (3.5-inch, double density)")},
        {{80, 2, 15}, QT_TR_NOOP("1.2 MB (5.25-inch, high density)")},
        {{40, 2, 9}, QT_TR_NOOP("360 KB (5.25-inch, double-sided, 9 sectors)")},
        {{40, 2, 8}, QT_TR_NOOP("320 KB (5.25-inch, double-sided, 8 sectors)")},
        {{40, 1, 9}, QT_TR_NOOP("180 KB (5.25-inch, single-sided, 9 sectors)")},
        {{40, 1, 8}, QT_TR_NOOP("160 KB (5.25-inch, single-sided, 8 sectors)")},
    };
    for (const Format &f : formats)
        format->addItem(QObject::tr(f.name));
    format->setCurrentIndex(3);
    form->addRow(QObject::tr("Format:"), format);
    auto *note = new QLabel(QObject::tr("The disk is blank. Use FORMAT in DOS before storing files on it. "
                                        "The PC and PC/XT cannot use the two high-density formats."));
    note->setWordWrap(true);
    form->addRow(note);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(QObject::tr("Create..."));
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    form->addRow(buttons);
    if (dialog.exec() != QDialog::Accepted)
        return {};
    return saveNewImage(parent, dialog.windowTitle(), formats[format->currentIndex()].geometry);
}

QString createHardDiskImage(QWidget *parent, fb::DiskGeometry *geometry)
{
    struct Preset { const char *name; int cylinders, heads, sectors; };
    static const Preset presets[] = {
        {QT_TR_NOOP("10 MB - IBM PC/XT original"), 306, 4, 17},
        {QT_TR_NOOP("20 MB - 612 cylinders"), 612, 4, 17},
        {QT_TR_NOOP("20 MB - 615 cylinders"), 615, 4, 17},
        {QT_TR_NOOP("20 MB - 8 heads"), 306, 8, 17},
        {QT_TR_NOOP("32 MB - largest single DOS 2/3 partition"), 940, 4, 17},
        {QT_TR_NOOP("42 MB - AT only"), 980, 5, 17},
        {QT_TR_NOOP("117 MB - AT only"), 900, 15, 17},
        {QT_TR_NOOP("250 MB - AT only"), 485, 16, 63},
        {QT_TR_NOOP("528 MB - AT only, largest size"), 1024, 16, 63},
        {QT_TR_NOOP("Custom"), 0, 0, 0},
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
    auto *sectors = new QSpinBox;
    sectors->setRange(1, 63);
    sectors->setValue(17);
    auto *size = new QLabel;
    form->addRow(QObject::tr("Drive:"), preset);
    form->addRow(QObject::tr("Cylinders:"), cylinders);
    form->addRow(QObject::tr("Heads:"), heads);
    form->addRow(QObject::tr("Sectors per track:"), sectors);
    form->addRow(QObject::tr("Size:"), size);
    auto *note = new QLabel(QObject::tr("The PC and PC/XT need 17 sectors per track. The disk is blank: "
                                        "run FDISK and FORMAT in DOS to use it."));
    note->setWordWrap(true);
    form->addRow(note);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(QObject::tr("Create..."));
    form->addRow(buttons);

    auto chosen = [&] { return fb::DiskGeometry{cylinders->value(), heads->value(), sectors->value()}; };
    auto updateSize = [&] {
        size->setText(QObject::tr("%1 MB").arg(QLocale().toString(double(chosen().bytes()) / 1e6, 'f', 1)));
    };
    auto applyPreset = [&] {
        const Preset &p = presets[preset->currentIndex()];
        const bool custom = p.cylinders == 0;
        if (!custom) {
            cylinders->setValue(p.cylinders);
            heads->setValue(p.heads);
            sectors->setValue(p.sectors);
        }
        cylinders->setEnabled(custom);
        heads->setEnabled(custom);
        sectors->setEnabled(custom);
    };
    QObject::connect(preset, &QComboBox::currentIndexChanged, &dialog, applyPreset);
    QObject::connect(cylinders, &QSpinBox::valueChanged, &dialog, updateSize);
    QObject::connect(heads, &QSpinBox::valueChanged, &dialog, updateSize);
    QObject::connect(sectors, &QSpinBox::valueChanged, &dialog, updateSize);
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
