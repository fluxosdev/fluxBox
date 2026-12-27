#include "settings_dialog.h"

#include "disk_dialogs.h"
#include "rom_finder.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QTabWidget>
#include <QVBoxLayout>

namespace {

const char kDiskFilter[] = QT_TR_NOOP("Disk images (*.img *.ima *.dsk);;All files (*)");

void selectData(QComboBox *box, const QVariant &value)
{
    if (const int i = box->findData(value); i >= 0)
        box->setCurrentIndex(i);
}

std::filesystem::path pathOf(const QLineEdit *edit)
{
    const QString text = edit->text().trimmed();
    return text.isEmpty() ? std::filesystem::path() : toPath(QDir::fromNativeSeparators(text));
}

void setPath(QLineEdit *edit, const std::filesystem::path &path)
{
    edit->setText(QDir::toNativeSeparators(fromPath(path)));
}

} // namespace

SettingsDialog::SettingsDialog(const EmulatorConfig &c, QWidget *parent) : QDialog(parent)
{
    setWindowTitle(tr("Machine Settings"));

    issues_ = new QLabel;
    issues_->setWordWrap(true);
    issues_->setTextFormat(Qt::PlainText);
    buttons_ = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);

    auto *tabs = new QTabWidget;
    tabs->addTab(createSystemPage(), tr("System"));
    tabs->addTab(createDisksPage(), tr("Disks"));
    tabs->addTab(createRomsPage(), tr("ROMs"));

    auto *layout = new QVBoxLayout(this);
    layout->addWidget(tabs);
    layout->addWidget(issues_);
    layout->addWidget(buttons_);

    // Load the configuration into the widgets.
    const fb::MachineConfig &m = c.machine;
    selectData(machine_, int(m.machine));
    fillBiosList(m.bios);
    fillRamList(m.ramKb);
    setPath(customBios_, m.customBios);
    selectData(video_, int(m.video));
    selectData(phosphor_, c.phosphor);
    if (speed_->findData(c.speedPercent) < 0)
        speed_->addItem(tr("%1%").arg(c.speedPercent), c.speedPercent);
    selectData(speed_, c.speedPercent);
    selectData(floppyCount_, m.floppyDrives);
    for (size_t i = 0; i < floppies_.size(); ++i) {
        setPath(floppies_[i].path, m.floppies[i].image);
        floppies_[i].protect->setChecked(m.floppies[i].writeProtect);
    }
    for (size_t i = 0; i < hardDisks_.size(); ++i) {
        setPath(hardDisks_[i].path, m.hardDisks[i].image);
        hardDisks_[i].cylinders->setValue(m.hardDisks[i].cylinders);
        hardDisks_[i].heads->setValue(m.hardDisks[i].heads);
    }
    setPath(romFolder_, m.romDirectory);

    connect(machine_, &QComboBox::currentIndexChanged, this, [this] {
        fillBiosList(fb::defaultBios(machine()));
        refresh();
    });
    connect(bios_, &QComboBox::currentIndexChanged, this, [this] {
        fillRamList(ram_->currentData().toInt());
        refresh();
    });
    for (QComboBox *box : {ram_, video_, floppyCount_})
        connect(box, &QComboBox::currentIndexChanged, this, [this] { refresh(); });
    for (QLineEdit *edit : {customBios_, romFolder_, hardDisks_[0].path, hardDisks_[1].path})
        connect(edit, &QLineEdit::textChanged, this, [this] { refresh(); });
    for (const HardDiskRow &row : hardDisks_)
        for (QSpinBox *box : {row.cylinders, row.heads})
            connect(box, &QSpinBox::valueChanged, this, [this] { refresh(); });
    connect(buttons_, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons_, &QDialogButtonBox::rejected, this, &QDialog::reject);
    refresh();
    resize(620, sizeHint().height());
}

fb::MachineType SettingsDialog::machine() const { return fb::MachineType(machine_->currentData().toInt()); }
fb::BiosVersion SettingsDialog::bios() const { return fb::BiosVersion(bios_->currentData().toInt()); }

QWidget *SettingsDialog::pathRow(QLineEdit *edit, const QString &title, const QString &filter,
                                 bool folder, QWidget *extra)
{
    auto *row = new QWidget;
    auto *layout = new QHBoxLayout(row);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(edit, 1);
    auto *browse = new QPushButton(tr("Browse..."));
    layout->addWidget(browse);
    if (extra)
        layout->addWidget(extra);
    connect(browse, &QPushButton::clicked, this, [=, this] {
        const QString file = folder ? QFileDialog::getExistingDirectory(this, title, edit->text())
                                    : QFileDialog::getOpenFileName(this, title, edit->text(), filter);
        if (!file.isEmpty())
            edit->setText(QDir::toNativeSeparators(file));
    });
    return row;
}

QWidget *SettingsDialog::createSystemPage()
{
    auto *page = new QWidget;
    auto *form = new QFormLayout(page);

    machine_ = new QComboBox;
    machine_->addItem(tr("IBM PC (5150, 1981)"), int(fb::MachineType::Pc5150));
    machine_->addItem(tr("IBM PC/XT (5160, 1983)"), int(fb::MachineType::Xt5160));
    machine_->addItem(tr("Generic XT clone"), int(fb::MachineType::XtClone));
    form->addRow(tr("Machine:"), machine_);

    bios_ = new QComboBox;
    form->addRow(tr("BIOS:"), bios_);
    customBios_ = new QLineEdit;
    customBios_->setPlaceholderText(tr("Optional - replaces the BIOS above"));
    form->addRow(tr("Custom BIOS:"),
                 pathRow(customBios_, tr("Select BIOS Image"), tr("ROM images (*.bin *.rom);;All files (*)")));

    ram_ = new QComboBox;
    form->addRow(tr("Memory:"), ram_);

    video_ = new QComboBox;
    video_->addItem(tr("MDA - Monochrome Display Adapter"), int(fb::VideoType::Mda));
    video_->addItem(tr("CGA - Color/Graphics Adapter"), int(fb::VideoType::Cga));
    form->addRow(tr("Display:"), video_);
    phosphor_ = new QComboBox;
    phosphor_->addItem(tr("Green"), "green");
    phosphor_->addItem(tr("Amber"), "amber");
    phosphor_->addItem(tr("White"), "white");
    form->addRow(tr("MDA phosphor:"), phosphor_);

    speed_ = new QComboBox;
    speed_->addItem(tr("100% (4.77 MHz)"), 100);
    speed_->addItem(tr("200%"), 200);
    speed_->addItem(tr("400%"), 400);
    speed_->addItem(tr("Unlimited"), 0);
    form->addRow(tr("Speed:"), speed_);
    return page;
}

QWidget *SettingsDialog::createDisksPage()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);

    auto *floppyBox = new QGroupBox(tr("Floppy drives"));
    auto *floppyForm = new QFormLayout(floppyBox);
    floppyCount_ = new QComboBox;
    floppyCount_->addItem(tr("None"), 0);
    floppyCount_->addItem(tr("One"), 1);
    floppyCount_->addItem(tr("Two"), 2);
    floppyForm->addRow(tr("Drives:"), floppyCount_);
    for (size_t i = 0; i < floppies_.size(); ++i) {
        FloppyRow &row = floppies_[i];
        row.path = new QLineEdit;
        row.path->setPlaceholderText(tr("Empty"));
        row.path->setClearButtonEnabled(true);
        row.protect = new QCheckBox(tr("Write-protect"));
        row.container = pathRow(row.path, tr("Select Floppy Image"), tr(kDiskFilter), false, row.protect);
        floppyForm->addRow(tr("Drive %1:").arg(QChar('A' + int(i))), row.container);
    }
    layout->addWidget(floppyBox);

    auto *hardBox = new QGroupBox(tr("Hard disks (IBM Fixed Disk Adapter)"));
    auto *hardForm = new QFormLayout(hardBox);
    for (size_t i = 0; i < hardDisks_.size(); ++i) {
        HardDiskRow &row = hardDisks_[i];
        row.path = new QLineEdit;
        row.path->setPlaceholderText(tr("Not fitted"));
        row.path->setClearButtonEnabled(true);
        auto *create = new QPushButton(tr("New..."));
        hardForm->addRow(tr("Disk %1:").arg(i + 1),
                         pathRow(row.path, tr("Select Hard Disk Image"), tr(kDiskFilter), false, create));

        auto *geometry = new QWidget;
        auto *line = new QHBoxLayout(geometry);
        line->setContentsMargins(0, 0, 0, 0);
        row.cylinders = new QSpinBox;
        row.cylinders->setRange(0, 1024);
        row.heads = new QSpinBox;
        row.heads->setRange(0, 16);
        for (QSpinBox *box : {row.cylinders, row.heads})
            box->setSpecialValueText(tr("Auto"));
        line->addWidget(new QLabel(tr("Cylinders")));
        line->addWidget(row.cylinders);
        line->addWidget(new QLabel(tr("Heads")));
        line->addWidget(row.heads);
        line->addWidget(new QLabel(tr("17 sectors per track")));
        line->addStretch();
        hardForm->addRow(QString(), geometry);

        // A geometry belongs to its image; a different file starts over.
        connect(row.path, &QLineEdit::textEdited, this, [&row] {
            row.cylinders->setValue(0);
            row.heads->setValue(0);
        });
        connect(create, &QPushButton::clicked, this, [this, &row] {
            fb::DiskGeometry g;
            const QString file = createHardDiskImage(this, &g);
            if (file.isEmpty())
                return;
            row.path->setText(QDir::toNativeSeparators(file));
            row.cylinders->setValue(g.cylinders);
            row.heads->setValue(g.heads);
        });
    }
    layout->addWidget(hardBox);
    layout->addStretch();
    return page;
}

QWidget *SettingsDialog::createRomsPage()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    auto *intro = new QLabel(tr("fluxBox runs IBM's original ROMs, which are copyrighted and not included. "
                                "Files are recognised by content, so their names do not matter."));
    intro->setWordWrap(true);
    layout->addWidget(intro);
    romFolder_ = new QLineEdit;
    romFolder_->setPlaceholderText(tr("Automatic"));
    romFolder_->setClearButtonEnabled(true);
    auto *rescan = new QPushButton(tr("Rescan"));
    layout->addWidget(pathRow(romFolder_, tr("Select ROM Folder"), {}, true, rescan));
    romStatus_ = new QLabel;
    romStatus_->setWordWrap(true);
    romStatus_->setTextFormat(Qt::PlainText);
    romStatus_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(romStatus_);
    layout->addStretch();
    connect(rescan, &QPushButton::clicked, this, [this] { refresh(true); });
    return page;
}

void SettingsDialog::fillBiosList(fb::BiosVersion preferred)
{
    const QSignalBlocker blocker(bios_);
    bios_->clear();
    for (const fb::BiosInfo &b : fb::biosList())
        if (b.machine == machine())
            bios_->addItem(tr(b.name), int(b.version));
    selectData(bios_, int(preferred));
    fillRamList(ram_->currentData().toInt());
}

void SettingsDialog::fillRamList(int preferredKb)
{
    const QSignalBlocker blocker(ram_);
    ram_->clear();
    int best = 0;
    for (int kb : fb::ramSizes(bios())) {
        ram_->addItem(tr("%1 KB").arg(kb), kb);
        if (kb <= preferredKb)
            best = ram_->count() - 1;
    }
    ram_->setCurrentIndex(best);  // the largest size not above the old one
}

EmulatorConfig SettingsDialog::config() const
{
    EmulatorConfig c;
    fb::MachineConfig &m = c.machine;
    m.machine = machine();
    m.bios = bios();
    m.customBios = pathOf(customBios_);
    m.ramKb = ram_->currentData().toInt();
    m.video = fb::VideoType(video_->currentData().toInt());
    m.floppyDrives = floppyCount_->currentData().toInt();
    for (size_t i = 0; i < floppies_.size(); ++i)
        m.floppies[i] = {pathOf(floppies_[i].path), floppies_[i].protect->isChecked()};
    for (size_t i = 0; i < hardDisks_.size(); ++i) {
        m.hardDisks[i].image = pathOf(hardDisks_[i].path);
        if (!m.hardDisks[i].image.empty()) {
            m.hardDisks[i].cylinders = hardDisks_[i].cylinders->value();
            m.hardDisks[i].heads = hardDisks_[i].heads->value();
        }
    }
    m.romDirectory = pathOf(romFolder_);
    c.speedPercent = speed_->currentData().toInt();
    c.phosphor = phosphor_->currentData().toString();
    return c;
}

void SettingsDialog::refresh(bool rescanRoms)
{
    const fb::MachineConfig m = config().machine;
    phosphor_->setEnabled(m.video == fb::VideoType::Mda);
    bios_->setEnabled(m.customBios.empty());
    for (size_t i = 0; i < floppies_.size(); ++i)
        floppies_[i].container->setEnabled(int(i) < m.floppyDrives);

    QStringList lines;
    bool fatal = false;
    for (const fb::ConfigIssue &issue : fb::validate(m)) {
        lines << (issue.fatal ? tr("Error: ") : tr("Note: ")) + QString::fromStdString(issue.message);
        fatal |= issue.fatal;
    }

    const fb::SystemRoms roms = findRoms(m, rescanRoms);
    QStringList status;
    if (roms.ok()) {
        status << tr("All ROMs this machine needs were found.");
    } else {
        lines << tr("Error: ROM images are missing; see the ROMs tab.");
        status << tr("Missing ROM images:");
        for (const std::string &rom : roms.missing)
            status << "  - " + QString::fromStdString(rom);
    }
    for (const std::string &warning : roms.warnings)
        status << tr("Note: ") + QString::fromStdString(warning);
    status << QString() << tr("Searched folders:");
    for (const QString &folder : romSearchFolders(m.romDirectory))
        status << "  " + QDir::toNativeSeparators(folder);
    romStatus_->setText(status.join('\n'));

    issues_->setText(lines.join('\n'));
    issues_->setVisible(!lines.isEmpty());
    // Missing ROMs do not block saving a configuration, only starting it.
    buttons_->button(QDialogButtonBox::Ok)->setEnabled(!fatal);
}
