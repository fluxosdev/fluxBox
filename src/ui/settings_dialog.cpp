#include "settings_dialog.h"

#include "core/cpu386.h"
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

#include <algorithm>

namespace {

const char kDiskFilter[] = QT_TR_NOOP("Disk images (*.img *.ima *.dsk);;All files (*)");
const char kCdFilter[] = QT_TR_NOOP("CD-ROM images (*.iso *.cue *.bin);;All files (*)");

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
    tabs->addTab(createPortsPage(), tr("Ports"));
    tabs->addTab(createSoundPage(), tr("Sound"));
    tabs->addTab(createNetworkPage(), tr("Network"));
    tabs->addTab(createRomsPage(), tr("ROMs"));

    auto *layout = new QVBoxLayout(this);
    layout->addWidget(tabs);
    layout->addWidget(issues_);
    layout->addWidget(buttons_);

    // Load the configuration into the widgets.
    const fb::MachineConfig &m = c.machine;
    selectData(machine_, int(m.machine));
    setPath(customBios_, m.customBios);
    setPath(customVideoBios_, m.customVideoBios);
    fillBiosList(m.bios);
    fillRamList(m.ramKb);
    fillCpuList(m.cpuMhz);
    fpu_->setChecked(m.fpu);
    recompiler_->setChecked(m.recompiler);
    selectData(video_, int(m.video));
    selectData(phosphor_, c.phosphor);
    if (speed_->findData(c.speedPercent) < 0)
        speed_->addItem(tr("%1%").arg(c.speedPercent), c.speedPercent);
    selectData(speed_, c.speedPercent);
    selectData(floppyCount_, m.floppyDrives);
    for (size_t i = 0; i < floppies_.size(); ++i) {
        setPath(floppies_[i].path, m.floppies[i].image);
        selectData(floppies_[i].type, int(m.floppies[i].type));
        floppies_[i].protect->setChecked(m.floppies[i].writeProtect);
    }
    for (size_t i = 0; i < hardDisks_.size(); ++i) {
        setPath(hardDisks_[i].path, m.hardDisks[i].image);
        hardDisks_[i].cylinders->setValue(m.hardDisks[i].cylinders);
        hardDisks_[i].heads->setValue(m.hardDisks[i].heads);
        hardDisks_[i].sectors->setValue(m.hardDisks[i].sectors);
    }
    cdrom_->setChecked(m.cdrom.fitted);
    setPath(cdImage_, m.cdrom.image);
    for (size_t i = 0; i < serial_.size(); ++i) {
        selectData(serial_[i].device, int(m.serial[i].type));
        setPath(serial_[i].file, m.serial[i].file);
    }
    ps2Mouse_->setChecked(m.ps2Mouse);
    soundBlaster_->setChecked(m.soundBlaster.fitted);
    selectData(soundPort_, m.soundBlaster.port);
    selectData(soundIrq_, m.soundBlaster.irq);
    network_->setChecked(m.network.fitted);
    selectData(networkPort_, m.network.port);
    fillNetworkIrqList(m.network.irq);
    networkConnected_->setChecked(m.network.connected);
    setPath(romFolder_, m.romDirectory);
    searchedFolder_ = pathOf(romFolder_);

    connect(machine_, &QComboBox::currentIndexChanged, this, [this] {
        fillBiosList(fb::defaultBios(machine()));
        const fb::MachineConfig m = config().machine;
        if (m.isAt())  // what these machines were usually sold with, or better
            fillRamList(std::max(m.is32Bit() ? 4096 : 640, m.ramKb));
        if (m.is486() && m.serial[0].type != fb::SerialType::Mouse && m.serial[1].type != fb::SerialType::Mouse)
            ps2Mouse_->setChecked(true);
        if (m.is32Bit() && (m.video == fb::VideoType::Mda || m.video == fb::VideoType::Cga))
            selectData(video_, int(fb::VideoType::Vga));
        fillCpuList(0);
        fillNetworkIrqList(networkIrq_->currentData().toInt());
        const bool clone = m.isAt() && m.machine != fb::MachineType::At5170;
        for (const FloppyRow &row : floppies_)
            selectData(row.type, int(clone ? fb::FloppyType::M1_44 : fb::FloppyType::M1_2));
        refresh();
    });
    connect(bios_, &QComboBox::currentIndexChanged, this, [this] {
        fillRamList(ram_->currentData().toInt());
        fillCpuList(0);
        refresh();
    });
    for (QComboBox *box : {cpu_, ram_, video_, floppyCount_, floppies_[0].type, floppies_[1].type, serial_[0].device,
                          serial_[1].device, soundPort_, soundIrq_, networkPort_, networkIrq_})
        connect(box, &QComboBox::currentIndexChanged, this, [this] { refresh(); });
    for (QCheckBox *box : {ps2Mouse_, soundBlaster_, network_, cdrom_})
        connect(box, &QCheckBox::toggled, this, [this] { refresh(); });
    for (QLineEdit *edit : {customVideoBios_, hardDisks_[0].path, hardDisks_[1].path, serial_[0].file,
                            serial_[1].file})
        connect(edit, &QLineEdit::textChanged, this, [this] { refresh(); });
    // Searching a folder can take seconds, and on the way to C:\ROMs there is all of C:.
    connect(romFolder_, &QLineEdit::editingFinished, this, [this] {
        const std::filesystem::path folder = pathOf(romFolder_);
        if (folder == searchedFolder_)
            return;
        searchedFolder_ = folder;
        refresh();
    });
    connect(customBios_, &QLineEdit::textChanged, this, [this] {
        fillCpuList(cpu_->currentData().toInt());  // a custom BIOS has no known limits
        refresh();
    });
    for (const HardDiskRow &row : hardDisks_)
        for (QSpinBox *box : {row.cylinders, row.heads, row.sectors})
            connect(box, &QSpinBox::valueChanged, this, [this] { refresh(); });
    connect(buttons_, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons_, &QDialogButtonBox::rejected, this, &QDialog::reject);
    refresh();
    resize(620, sizeHint().height());
}

fb::MachineType SettingsDialog::machine() const { return fb::MachineType(machine_->currentData().toInt()); }
fb::BiosVersion SettingsDialog::bios() const { return fb::BiosVersion(bios_->currentData().toInt()); }

void SettingsDialog::setChosenPath(QLineEdit *edit, const QString &file)
{
    const QString text = QDir::toNativeSeparators(file);
    if (text == edit->text())
        return;
    edit->setText(text);
    emit edit->textEdited(text);
    emit edit->editingFinished();
}

QWidget *SettingsDialog::pathRow(QLineEdit *edit, const QString &title, const QString &filter,
                                 bool folder, QWidget *extra, bool save)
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
                             : save ? QFileDialog::getSaveFileName(this, title, edit->text(), filter, nullptr,
                                                                   QFileDialog::DontConfirmOverwrite)
                                    : QFileDialog::getOpenFileName(this, title, edit->text(), filter);
        if (!file.isEmpty())
            setChosenPath(edit, file);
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
    machine_->addItem(tr("IBM PC/AT (5170, 1984)"), int(fb::MachineType::At5170));
    machine_->addItem(tr("Generic 286 PC"), int(fb::MachineType::Generic286));
    machine_->addItem(tr("Generic 386 PC"), int(fb::MachineType::Generic386));
    machine_->addItem(tr("Generic 486 PC"), int(fb::MachineType::Generic486));
    form->addRow(tr("Machine:"), machine_);

    bios_ = new QComboBox;
    form->addRow(tr("BIOS:"), bios_);
    customBios_ = new QLineEdit;
    customBios_->setPlaceholderText(tr("Optional - replaces the BIOS above"));
    form->addRow(tr("Custom BIOS:"),
                 pathRow(customBios_, tr("Select BIOS Image"), tr("ROM images (*.bin *.rom);;All files (*)")));

    cpu_ = new QComboBox;
    form->addRow(tr("Processor:"), cpu_);
    fpu_ = new QCheckBox;
    form->addRow(tr("Coprocessor:"), fpu_);
    recompiler_ = new QCheckBox(tr("Translate 80386 and 80486 code for this computer"));
    recompiler_->setToolTip(tr("Much faster than interpreting it. Interrupts can come a few microseconds later."));
    form->addRow(tr("Recompiler:"), recompiler_);
    ram_ = new QComboBox;
    form->addRow(tr("Memory:"), ram_);

    video_ = new QComboBox;
    video_->addItem(tr("MDA - Monochrome Display Adapter"), int(fb::VideoType::Mda));
    video_->addItem(tr("CGA - Color/Graphics Adapter"), int(fb::VideoType::Cga));
    video_->addItem(tr("EGA - Enhanced Graphics Adapter, 256 KB"), int(fb::VideoType::Ega));
    video_->addItem(tr("VGA - Video Graphics Array, 256 KB"), int(fb::VideoType::Vga));
    form->addRow(tr("Display:"), video_);
    customVideoBios_ = new QLineEdit;
    customVideoBios_->setPlaceholderText(tr("Optional - replaces the EGA's or VGA's own BIOS"));
    form->addRow(tr("Custom video BIOS:"),
                 pathRow(customVideoBios_, tr("Select Video BIOS Image"), tr("ROM images (*.bin *.rom);;All files (*)")));
    phosphor_ = new QComboBox;
    phosphor_->addItem(tr("Green"), "green");
    phosphor_->addItem(tr("Amber"), "amber");
    phosphor_->addItem(tr("White"), "white");
    form->addRow(tr("MDA phosphor:"), phosphor_);

    speed_ = new QComboBox;
    speed_->addItem(tr("100% (original speed)"), 100);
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
        row.type = new QComboBox;
        for (fb::FloppyType type : {fb::FloppyType::K360, fb::FloppyType::M1_2, fb::FloppyType::K720, fb::FloppyType::M1_44})
            row.type->addItem(QString::fromLatin1(fb::floppyTypeName(type)), int(type));
        auto *options = new QWidget;
        auto *line = new QHBoxLayout(options);
        line->setContentsMargins(0, 0, 0, 0);
        row.protect = new QCheckBox(tr("Write-protect"));
        line->addWidget(row.type);
        line->addWidget(row.protect);
        row.container = pathRow(row.path, tr("Select Floppy Image"), tr(kDiskFilter), false, options);
        floppyForm->addRow(tr("Drive %1:").arg(QChar('A' + int(i))), row.container);
    }
    layout->addWidget(floppyBox);

    auto *hardBox = new QGroupBox(tr("Hard disks"));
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
        row.sectors = new QSpinBox;
        row.sectors->setRange(0, 63);
        for (QSpinBox *box : {row.cylinders, row.heads, row.sectors})
            box->setSpecialValueText(tr("Auto"));
        line->addWidget(new QLabel(tr("Cylinders")));
        line->addWidget(row.cylinders);
        line->addWidget(new QLabel(tr("Heads")));
        line->addWidget(row.heads);
        line->addWidget(new QLabel(tr("Sectors")));
        line->addWidget(row.sectors);
        line->addStretch();
        hardForm->addRow(QString(), geometry);

        // A geometry belongs to its image; a different file starts over.
        connect(row.path, &QLineEdit::textEdited, this, [&row] {
            row.cylinders->setValue(0);
            row.heads->setValue(0);
            row.sectors->setValue(0);
        });
        connect(create, &QPushButton::clicked, this, [this, &row] {
            fb::DiskGeometry g;
            const QString file = createHardDiskImage(this, &g);
            if (file.isEmpty())
                return;
            row.path->setText(QDir::toNativeSeparators(file));
            row.cylinders->setValue(g.cylinders);
            row.heads->setValue(g.heads);
            row.sectors->setValue(g.sectors);
        });
    }
    layout->addWidget(hardBox);

    auto *cdBox = new QGroupBox(tr("CD-ROM drive"));
    auto *cdForm = new QFormLayout(cdBox);
    cdrom_ = new QCheckBox(tr("IDE drive on the secondary channel (170h, IRQ 15)"));
    cdForm->addRow(tr("Drive:"), cdrom_);
    cdImage_ = new QLineEdit;
    cdImage_->setPlaceholderText(tr("Empty"));
    cdImage_->setClearButtonEnabled(true);
    cdForm->addRow(tr("Disc:"), pathRow(cdImage_, tr("Select CD-ROM Image"), tr(kCdFilter)));
    layout->addWidget(cdBox);
    layout->addStretch();
    return page;
}

QWidget *SettingsDialog::createPortsPage()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    for (size_t i = 0; i < serial_.size(); ++i) {
        SerialRow &row = serial_[i];
        auto *box = new QGroupBox(tr("Serial port COM%1").arg(i + 1));
        auto *form = new QFormLayout(box);
        row.device = new QComboBox;
        row.device->addItem(tr("Not fitted"), int(fb::SerialType::None));
        row.device->addItem(tr("Fitted, nothing connected"), int(fb::SerialType::Open));
        row.device->addItem(tr("Microsoft serial mouse"), int(fb::SerialType::Mouse));
        row.device->addItem(tr("Record output to a file"), int(fb::SerialType::File));
        form->addRow(tr("Device:"), row.device);
        row.file = new QLineEdit;
        row.fileRow = pathRow(row.file, tr("Record Serial Output To"), tr("Text files (*.txt);;All files (*)"), false,
                              nullptr, true);
        form->addRow(tr("File:"), row.fileRow);
        layout->addWidget(box);
    }
    ps2Mouse_ = new QCheckBox(tr("PS/2 mouse next to the keyboard"));
    layout->addWidget(ps2Mouse_);
    auto *note = new QLabel(tr("A mouse needs a driver in DOS, such as MOUSE.COM or CTMOUSE. Click in the machine's "
                               "picture to use it; Ctrl+F11 or the middle button gives the mouse back to your "
                               "computer. A recording is added to the end of an existing file."));
    note->setWordWrap(true);
    layout->addWidget(note);
    layout->addStretch();
    return page;
}

QWidget *SettingsDialog::createSoundPage()
{
    auto *page = new QWidget;
    auto *form = new QFormLayout(page);
    soundBlaster_ = new QCheckBox(tr("Sound Blaster 1.0"));
    form->addRow(tr("Sound card:"), soundBlaster_);
    soundPort_ = new QComboBox;
    for (int port = 0x210; port <= 0x260; port += 0x10)
        soundPort_->addItem(tr("%1h").arg(port, 0, 16), port);
    form->addRow(tr("Ports from:"), soundPort_);
    soundIrq_ = new QComboBox;
    for (int irq : {2, 3, 5, 7})
        soundIrq_->addItem(tr("IRQ %1").arg(irq), irq);
    form->addRow(tr("Interrupt:"), soundIrq_);
    form->addRow(tr("DMA:"), new QLabel(tr("Channel 1")));
    auto *note = new QLabel(tr("Programs must be told the same settings. Many read them from the environment, for "
                               "example after SET BLASTER=A220 I7 D1 T1 in AUTOEXEC.BAT. The card also has the "
                               "AdLib's FM music and the Game Blaster's chips."));
    note->setWordWrap(true);
    form->addRow(note);
    return page;
}

QWidget *SettingsDialog::createNetworkPage()
{
    auto *page = new QWidget;
    auto *form = new QFormLayout(page);
    network_ = new QCheckBox;
    form->addRow(tr("Network card:"), network_);
    networkPort_ = new QComboBox;
    for (int port : {0x280, 0x300, 0x320, 0x340, 0x360})
        networkPort_->addItem(tr("%1h").arg(port, 0, 16), port);
    form->addRow(tr("Ports from:"), networkPort_);
    networkIrq_ = new QComboBox;
    form->addRow(tr("Interrupt:"), networkIrq_);
    networkConnected_ = new QCheckBox(tr("Connect it to the internet through this computer (SLiRP)"));
    form->addRow(tr("Cable:"), networkConnected_);
    auto *note = new QLabel(tr("The machine needs a driver for the card, such as NE2000.COM, that is told the same "
                               "settings. It gets its address by DHCP; by hand it is 10.0.2.15, with the router "
                               "10.0.2.2 and the name server 10.0.2.3. The machine can reach the internet, your "
                               "local network and, as 10.0.2.2, this computer. Old systems have no protection: "
                               "leave the cable out for software that you do not trust."));
    note->setWordWrap(true);
    form->addRow(note);
    return page;
}

QWidget *SettingsDialog::createRomsPage()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    auto *intro = new QLabel(tr("fluxBox runs the machines' real ROMs. The open-source GLaBIOS, Atlas 286 and "
                                "SeaBIOS are included; IBM's ROMs are copyrighted and are not. "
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
    connect(rescan, &QPushButton::clicked, this, [this] {
        searchedFolder_ = pathOf(romFolder_);
        refresh(true);
    });
    return page;
}

void SettingsDialog::fillBiosList(fb::BiosVersion preferred)
{
    const QSignalBlocker blocker(bios_);
    bios_->clear();
    for (const fb::BiosInfo &b : fb::biosList())
        if (b.fits(machine()))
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
        const bool megabytes = machine() == fb::MachineType::Generic386 || machine() == fb::MachineType::Generic486;
        ram_->addItem(megabytes && kb % 1024 == 0 ? tr("%1 MB").arg(kb / 1024)
                      : kb > 640 ? tr("%1 KB (640 KB and %2 KB extended)").arg(kb).arg(kb - 640)
                                 : tr("%1 KB").arg(kb), kb);
        if (kb <= preferredKb)
            best = ram_->count() - 1;
    }
    ram_->setCurrentIndex(best);  // the largest size not above the old one
}

void SettingsDialog::fillCpuList(int preferredMhz)
{
    const QSignalBlocker blocker(cpu_);
    const fb::BiosInfo &info = fb::biosInfo(bios());
    cpu_->clear();
    const char *const name = machine() == fb::MachineType::Generic486   ? "80486"
                             : machine() == fb::MachineType::Generic386 ? "80386" : "80286";
    for (int mhz : fb::cpuSpeeds(machine(), customBios_->text().trimmed().isEmpty() ? info.maxMhz : 0))
        cpu_->addItem(tr("%1, %2 MHz").arg(name).arg(mhz), mhz);
    cpu_->setEnabled(cpu_->count() > 1);
    if (cpu_->count() == 0)
        cpu_->addItem(tr("8088, 4.77 MHz"), 0);
    fb::MachineConfig usual;
    usual.machine = machine();
    usual.bios = bios();
    selectData(cpu_, preferredMhz ? preferredMhz : usual.clockMhz());
}

void SettingsDialog::fillNetworkIrqList(int preferred)
{
    const QSignalBlocker blocker(networkIrq_);
    fb::MachineConfig m;
    m.machine = machine();
    networkIrq_->clear();
    for (int irq : fb::networkIrqs(m.isAt()))
        networkIrq_->addItem(irq == 2 && m.isAt() ? tr("IRQ 2 (9)") : tr("IRQ %1").arg(irq), irq);
    selectData(networkIrq_, fb::NetworkCardConfig().irq);
    selectData(networkIrq_, preferred);
}

EmulatorConfig SettingsDialog::config() const
{
    EmulatorConfig c;
    fb::MachineConfig &m = c.machine;
    m.machine = machine();
    m.bios = bios();
    m.customBios = pathOf(customBios_);
    m.customVideoBios = pathOf(customVideoBios_);
    m.cpuMhz = cpu_->currentData().toInt();
    m.fpu = fpu_->isChecked();
    m.recompiler = recompiler_->isChecked();
    m.ramKb = ram_->currentData().toInt();
    m.video = fb::VideoType(video_->currentData().toInt());
    m.floppyDrives = floppyCount_->currentData().toInt();
    for (size_t i = 0; i < floppies_.size(); ++i)
        m.floppies[i] = {pathOf(floppies_[i].path), floppies_[i].protect->isChecked(),
                         fb::FloppyType(floppies_[i].type->currentData().toInt())};
    for (size_t i = 0; i < hardDisks_.size(); ++i) {
        m.hardDisks[i].image = pathOf(hardDisks_[i].path);
        if (!m.hardDisks[i].image.empty()) {
            m.hardDisks[i].cylinders = hardDisks_[i].cylinders->value();
            m.hardDisks[i].heads = hardDisks_[i].heads->value();
            m.hardDisks[i].sectors = hardDisks_[i].sectors->value();
        }
    }
    m.cdrom = {cdrom_->isChecked(), pathOf(cdImage_)};
    for (size_t i = 0; i < serial_.size(); ++i) {
        m.serial[i].type = fb::SerialType(serial_[i].device->currentData().toInt());
        if (m.serial[i].type == fb::SerialType::File)
            m.serial[i].file = pathOf(serial_[i].file);
    }
    m.ps2Mouse = ps2Mouse_->isChecked();
    m.soundBlaster = {soundBlaster_->isChecked(), soundPort_->currentData().toInt(), soundIrq_->currentData().toInt()};
    m.network = {network_->isChecked(), networkPort_->currentData().toInt(), networkIrq_->currentData().toInt(),
                 networkConnected_->isChecked()};
    m.romDirectory = pathOf(romFolder_);
    c.speedPercent = speed_->currentData().toInt();
    c.phosphor = phosphor_->currentData().toString();
    return c;
}

void SettingsDialog::refresh(bool rescanRoms)
{
    fb::MachineConfig m = config().machine;
    m.romDirectory = searchedFolder_;
    phosphor_->setEnabled(m.video == fb::VideoType::Mda);
    fpu_->setText(m.is486() ? tr("Built in (80486DX; without it, an 80486SX)")
                            : tr("Intel %1 math coprocessor").arg(m.fpuName()));
    recompiler_->setEnabled(m.is32Bit() && fb::Cpu386::canRecompile());
    ps2Mouse_->setEnabled(m.hasMousePort());
    cdrom_->setEnabled(m.isAt());
    cdImage_->parentWidget()->setEnabled(m.hasCdrom());
    soundPort_->setEnabled(m.soundBlaster.fitted);
    soundIrq_->setEnabled(m.soundBlaster.fitted);
    network_->setText(m.isAt() ? tr("NE2000") : tr("NE1000, the NE2000 for 8-bit slots"));
    for (QWidget *widget : std::initializer_list<QWidget *>{networkPort_, networkIrq_, networkConnected_})
        widget->setEnabled(m.network.fitted);
    bios_->setEnabled(m.customBios.empty());
    customVideoBios_->parentWidget()->setEnabled(m.video == fb::VideoType::Ega || m.video == fb::VideoType::Vga);
    for (size_t i = 0; i < floppies_.size(); ++i) {
        floppies_[i].container->setEnabled(int(i) < m.floppyDrives);
        floppies_[i].type->setVisible(m.isAt());
    }
    for (const SerialRow &row : serial_)
        row.fileRow->setEnabled(fb::SerialType(row.device->currentData().toInt()) == fb::SerialType::File);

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
        lines << tr("Error: ROM images are missing; see the ROMs tab, or choose an open-source BIOS.");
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
