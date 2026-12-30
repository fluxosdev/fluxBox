#include "main_window.h"

#include "audio_output.h"
#include "core/ascii_keys.h"
#include "disk_dialogs.h"
#include "emulator_thread.h"
#include "portable.h"
#include "rom_finder.h"
#include "screen_widget.h"
#include "settings_dialog.h"

#include <QActionGroup>
#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QLabel>
#include <QMenuBar>
#include <QMessageBox>
#include <QSettings>
#include <QStatusBar>
#include <QTimer>
#include <QToolBar>

namespace {

constexpr int kMaxRecent = 8;

QString configFilter() { return MainWindow::tr("fluxBox configurations (*.fluxbox);;All files (*)"); }
QString diskFilter() { return MainWindow::tr("Disk images (*.img *.ima *.dsk);;All files (*)"); }
QString cdFilter() { return MainWindow::tr("CD-ROM images (*.iso *.cue *.bin);;All files (*)"); }

// Whether `next` has another drive in this place, or none.
bool driveChanges(const fb::MachineConfig &now, const fb::MachineConfig &next, int drive)
{
    return drive >= next.floppyDrives || now.floppyType(drive) != next.floppyType(drive);
}

// Of the files dropped on the picture. The others, .bin too, are taken for diskettes.
bool isCdImage(const QString &file)
{
    return QStringList{"iso", "cue"}.contains(QFileInfo(file).suffix(), Qt::CaseInsensitive);
}

} // namespace

MainWindow::MainWindow() : audio_(std::make_unique<AudioOutput>())
{
    screen_ = new ScreenWidget;
    setCentralWidget(screen_);
    createActions();
    createStatusBar();

    connect(screen_, &ScreenWidget::keyChanged, this, [this](uint16_t code, bool pressed) {
        if (thread_)
            thread_->post([=](fb::Machine &m) { m.key(code, pressed); });
    });
    connect(screen_, &ScreenWidget::mouseMoved, this, [this](int dx, int dy, int buttons) {
        if (thread_)
            thread_->post([=](fb::Machine &m) { m.moveMouse(dx, dy, buttons); });
    });
    connect(screen_, &ScreenWidget::mouseCaptureChanged, this, [this](bool captured) {
        releaseMouse_->setEnabled(captured);
        if (captured)
            statusBar()->showMessage(tr("Ctrl+F11 or the middle button releases the mouse"));
        else
            statusBar()->clearMessage();
    });
    connect(screen_, &ScreenWidget::fileDropped, this, [this](const QString &file) {
        if (file.endsWith(".fluxbox", Qt::CaseInsensitive)) {
            if (confirmDiscard() && openConfig(file))
                powerOn();
        } else if (isCdImage(file)) {
            insertCdImage(file);
        } else {
            insertFloppyImage(0, file, shownMachine().floppies[0].writeProtect);
        }
    });

    // The BIOS buffers only 15 keys, so feed characters at a pace it can take.
    typingTimer_ = new QTimer(this);
    typingTimer_->setInterval(60);
    connect(typingTimer_, &QTimer::timeout, this, &MainWindow::typeNext);

    setCurrentFile({});
    updateUi();
    const QByteArray geometry = QSettings().value("windowGeometry").toByteArray();
    if (geometry.isEmpty() || !restoreGeometry(geometry))
        adjustSize();
}

MainWindow::~MainWindow() { powerOff(); }

// ---------------------------------------------------------------------------
// Menus
// ---------------------------------------------------------------------------

void MainWindow::createActions()
{
    // Shortcuts use F11 and F12 because every other key belongs to the
    // emulated keyboard while the screen has focus.
    QMenu *machine = menuBar()->addMenu(tr("&Machine"));
    power_ = machine->addAction(tr("Power &On"), this, [this] { thread_ ? powerOff() : void(powerOn()); });
    reset_ = machine->addAction(tr("&Reset (Power Cycle)"), this, &MainWindow::reset);
    ctrlAltDel_ = machine->addAction(tr("Send &Ctrl+Alt+Del"), QKeySequence("Ctrl+F12"), this,
                                     [this] { sendKeys({0x1D, 0x38, 0x53}); });
    sendF11_ = machine->addAction(tr("Send F11"), this, [this] { sendKeys({0x57}); });
    sendF12_ = machine->addAction(tr("Send F12"), this, [this] { sendKeys({0x58}); });
    pause_ = machine->addAction(tr("&Pause"));
    pause_->setShortcut(QKeySequence("F12"));
    pause_->setCheckable(true);
    connect(pause_, &QAction::toggled, this, [this](bool on) {
        if (thread_)
            thread_->setPaused(on);
        updateUi();
    });
    QMenu *speed = machine->addMenu(tr("&Speed"));
    speedGroup_ = new QActionGroup(this);
    for (int percent : {100, 200, 400, 0}) {
        QAction *a = speed->addAction(percent == 0     ? tr("Unlimited")
                                      : percent == 100 ? tr("100% (original speed)")
                                                       : tr("%1%").arg(percent));
        a->setCheckable(true);
        a->setData(percent);
        speedGroup_->addAction(a);
        connect(a, &QAction::triggered, this, [this, percent] { setSpeed(percent); });
    }
    releaseMouse_ = machine->addAction(tr("Release &Mouse"), QKeySequence("Ctrl+F11"), this,
                                       [this] { screen_->setMouseCaptured(false); });
    releaseMouse_->setEnabled(false);
    machine->addSeparator();
    paste_ = machine->addAction(tr("&Type Clipboard Text"), this, &MainWindow::pasteText);
    QAction *mute = machine->addAction(tr("M&ute Sound"));
    mute->setCheckable(true);
    connect(mute, &QAction::toggled, this, [this](bool on) { audio_->setMuted(on); });
    machine->addSeparator();
    machine->addAction(tr("E&xit"), this, &QWidget::close);

    QMenu *config = menuBar()->addMenu(tr("&Configuration"));
    config->addAction(tr("&New"), this, &MainWindow::newConfig);
    open_ = config->addAction(tr("&Open..."), this, &MainWindow::chooseConfig);
    recentMenu_ = config->addMenu(tr("Open &Recent"));
    save_ = config->addAction(tr("&Save"), this, &MainWindow::saveCurrentConfig);
    config->addAction(tr("Save &As..."), this, &MainWindow::saveConfigAs);
    config->addSeparator();
    settings_ = config->addAction(tr("S&ettings..."), this, &MainWindow::editSettings);
    updateRecentMenu();

    QMenu *disks = menuBar()->addMenu(tr("&Disks"));
    for (int i = 0; i < 2; ++i) {
        floppyMenu_[i] = disks->addMenu(QString());
        floppyMenu_[i]->addAction(tr("&Insert..."), this, [this, i] { insertFloppy(i); });
        eject_[i] = floppyMenu_[i]->addAction(tr("&Eject"), this, [this, i] { ejectFloppy(i); });
        protect_[i] = floppyMenu_[i]->addAction(tr("&Write-Protect"));
        protect_[i]->setCheckable(true);
        connect(protect_[i], &QAction::triggered, this, [this, i](bool on) { setWriteProtect(i, on); });
    }
    cdMenu_ = disks->addMenu(QString());
    cdMenu_->addAction(tr("&Insert..."), this, &MainWindow::insertCd);
    ejectCd_ = cdMenu_->addAction(tr("&Eject"), this, &MainWindow::ejectCd);
    disks->addSeparator();
    disks->addAction(tr("New &Floppy Image..."), this, [this] { createFloppyImage(this); });
    disks->addAction(tr("New &Hard Disk Image..."), this, [this] {
        const QString file = createHardDiskImage(this);
        if (!file.isEmpty())
            QMessageBox::information(this, tr("New Hard Disk Image"),
                                     tr("The image was created. Attach it under "
                                        "Configuration > Settings > Disks."));
    });

    QMenu *view = menuBar()->addMenu(tr("&View"));
    fullScreen_ = view->addAction(tr("&Full Screen"));
    fullScreen_->setShortcut(QKeySequence("F11"));
    fullScreen_->setCheckable(true);
    connect(fullScreen_, &QAction::toggled, this, &MainWindow::setFullScreen);
    addAction(fullScreen_);  // these must keep working with the menu bar hidden
    addAction(pause_);
    addAction(ctrlAltDel_);
    addAction(releaseMouse_);
    QAction *smooth = view->addAction(tr("&Smooth Scaling"));
    smooth->setCheckable(true);
    smooth->setChecked(QSettings().value("smoothScaling", true).toBool());
    screen_->setSmoothScaling(smooth->isChecked());
    connect(smooth, &QAction::toggled, this, [this](bool on) {
        QSettings().setValue("smoothScaling", on);
        screen_->setSmoothScaling(on);
    });
    screenshot_ = view->addAction(tr("Save S&creenshot..."), this, &MainWindow::saveScreenshot);

    menuBar()->addMenu(tr("&Help"))->addAction(tr("&About fluxBox"), this, [this] {
        QMessageBox::about(this, tr("About fluxBox"),
                           tr("<b>fluxBox %1</b><p>A low-level emulator of the IBM PC, PC/XT and PC/AT "
                              "and compatible computers.</p>").arg(QApplication::applicationVersion()));
    });

    QToolBar *bar = addToolBar(tr("Main"));
    bar->setObjectName("mainToolBar");
    bar->setMovable(false);
    bar->setContextMenuPolicy(Qt::PreventContextMenu);
    bar->addActions({power_, reset_, pause_});
    bar->addSeparator();
    bar->addActions({open_, save_, settings_});
}

void MainWindow::createStatusBar()
{
    machineLabel_ = new QLabel;
    statusBar()->addWidget(machineLabel_, 1);
    const QString names[] = {tr("A:"), tr("B:"), tr("HD"), tr("CD")};
    for (int i = 0; i < 4; ++i) {
        lights_[i] = new QLabel(names[i]);
        lights_[i]->setContentsMargins(6, 0, 6, 0);
        statusBar()->addPermanentWidget(lights_[i]);
    }
    speedLabel_ = new QLabel;
    speedLabel_->setMinimumWidth(fontMetrics().horizontalAdvance("00000%"));
    speedLabel_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    statusBar()->addPermanentWidget(speedLabel_);

    lightTimer_ = new QTimer(this);
    lightTimer_->setSingleShot(true);
    lightTimer_->setInterval(150);
    connect(lightTimer_, &QTimer::timeout, this, [this] { showDiskActivity(0); });
}

void MainWindow::showDiskActivity(int drives)
{
    for (int i = 0; i < 4; ++i)
        lights_[i]->setStyleSheet(drives & (1 << i) ? "background: #d03030; color: white;" : QString());
    if (drives)
        lightTimer_->start();
}

void MainWindow::updateUi()
{
    const bool on = thread_ != nullptr;
    const fb::MachineConfig &m = shownMachine();

    power_->setText(on ? tr("Power &Off") : tr("Power &On"));
    for (QAction *a : {reset_, pause_, ctrlAltDel_, paste_, screenshot_})
        a->setEnabled(on);
    for (QAction *a : {sendF11_, sendF12_})  // older keyboards do not have them
        a->setEnabled(on && m.is32Bit());
    for (QAction *a : speedGroup_->actions())
        a->setChecked(a->data().toInt() == config_.speedPercent);
    for (int i = 0; i < 2; ++i) {
        const QString file = fromPath(m.floppies[size_t(i)].image);
        floppyMenu_[i]->setTitle(tr("Floppy &%1: %2").arg(QChar('A' + i))
                                     .arg(file.isEmpty() ? tr("(empty)") : QFileInfo(file).fileName()));
        floppyMenu_[i]->setEnabled(i < m.floppyDrives);
        eject_[i]->setEnabled(!file.isEmpty());
        protect_[i]->setChecked(m.floppies[size_t(i)].writeProtect);
        lights_[i]->setVisible(i < m.floppyDrives);
    }
    const QString cd = m.hasCdrom() ? fromPath(m.cdrom.image) : QString();
    cdMenu_->setTitle(tr("&CD-ROM: %1").arg(!m.hasCdrom() ? tr("(no drive)") : cd.isEmpty() ? tr("(empty)") : QFileInfo(cd).fileName()));
    cdMenu_->setEnabled(m.hasCdrom());
    ejectCd_->setEnabled(!cd.isEmpty());
    lights_[2]->setVisible(m.hasHardDisk());
    lights_[3]->setVisible(m.hasCdrom());

    const QString names[] = {tr("IBM PC"), tr("IBM PC/XT"), tr("XT clone"), tr("IBM PC/AT"), tr("Generic 286"),
                             tr("Generic 386"), tr("Generic 486")};
    const QString adapters[] = {tr("MDA"), tr("CGA"), tr("EGA"), tr("VGA")};
    QString name = names[int(m.machine)];
    if (m.isAt())
        name = tr("%1, %2 MHz").arg(name).arg(m.clockMhz());
    if (m.fpu || m.is486())
        name += QStringLiteral(", ") + (m.fpu ? m.fpuName() : "80486SX");
    machineLabel_->setText(tr("%1, %2 KB, %3").arg(name).arg(m.ramKb).arg(adapters[int(m.video)]));
    if (!on || pause_->isChecked())
        speedLabel_->setText(on ? tr("Paused") : tr("Off"));
    if (!on)
        screen_->showMessage(tr("The machine is off.\n\nMachine > Power On starts it. "
                                "Configuration > Settings changes the hardware."));
    screen_->setMonitor(m.video, config_.phosphor);

    const QString title = configFile_.isEmpty() ? tr("Untitled") : QFileInfo(configFile_).completeBaseName();
    setWindowTitle(tr("%1[*] - fluxBox").arg(title));
    setWindowModified(modified_);
}

// ---------------------------------------------------------------------------
// Configuration files
// ---------------------------------------------------------------------------

void MainWindow::setModified(bool modified)
{
    modified_ = modified;
    updateUi();
}

void MainWindow::setCurrentFile(const QString &file)
{
    configFile_ = file;
    modified_ = false;
    if (!file.isEmpty()) {
        QSettings settings;
        QStringList recent = settings.value("recentConfigs").toStringList();
        const QString remembered = toRemembered(file);
        recent.removeAll(remembered);
        recent.prepend(remembered);
        settings.setValue("recentConfigs", recent.mid(0, kMaxRecent));
        settings.setValue("lastConfig", remembered);
        updateRecentMenu();
    }
}

void MainWindow::updateRecentMenu()
{
    recentMenu_->clear();
    const QStringList recent = QSettings().value("recentConfigs").toStringList();
    for (const QString &entry : recent) {
        const QString file = fromRemembered(entry);
        recentMenu_->addAction(QDir::toNativeSeparators(file), this, [this, file] {
            if (confirmDiscard())
                openConfig(file);
        });
    }
    recentMenu_->setEnabled(!recent.isEmpty());
}

bool MainWindow::confirmDiscard()
{
    if (!modified_)
        return true;
    const auto answer = QMessageBox::question(
        this, tr("Unsaved Configuration"), tr("Save the changes to this machine configuration?"),
        QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Save);
    if (answer == QMessageBox::Save)
        return saveCurrentConfig();
    return answer == QMessageBox::Discard;
}

void MainWindow::newConfig()
{
    if (!confirmDiscard())
        return;
    SettingsDialog dialog(EmulatorConfig(), this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    powerOff();
    config_ = dialog.config();
    setCurrentFile({});
    setModified(true);
}

void MainWindow::chooseConfig()
{
    if (!confirmDiscard())
        return;
    const QString file = QFileDialog::getOpenFileName(this, tr("Open Configuration"), configFile_, configFilter());
    if (!file.isEmpty())
        openConfig(file);
}

bool MainWindow::openConfig(const QString &file)
{
    EmulatorConfig loaded;
    QString error;
    if (!loadConfig(file, loaded, error)) {
        QMessageBox::warning(this, tr("Open Configuration"),
                             tr("%1 could not be opened.\n\n%2").arg(QDir::toNativeSeparators(file), error));
        return false;
    }
    powerOff();
    config_ = loaded;
    setCurrentFile(QFileInfo(file).absoluteFilePath());
    updateUi();
    return true;
}

void MainWindow::openLastConfig()
{
    const QString file = fromRemembered(QSettings().value("lastConfig").toString());
    if (!file.isEmpty() && QFileInfo::exists(file))
        openConfig(file);
}

bool MainWindow::saveCurrentConfig()
{
    if (configFile_.isEmpty())
        return saveConfigAs();
    QString error;
    if (!saveConfig(configFile_, config_, error)) {
        QMessageBox::warning(this, tr("Save Configuration"),
                             tr("The configuration could not be saved.\n\n%1").arg(error));
        return false;
    }
    setModified(false);
    return true;
}

bool MainWindow::saveConfigAs()
{
    QFileDialog dialog(this, tr("Save Configuration"), configFile_, configFilter());
    dialog.setAcceptMode(QFileDialog::AcceptSave);
    dialog.setDefaultSuffix("fluxbox");
    if (dialog.exec() != QDialog::Accepted)
        return false;
    const QString previous = configFile_;
    configFile_ = dialog.selectedFiles().value(0);
    if (!saveCurrentConfig()) {
        configFile_ = previous;
        updateUi();
        return false;
    }
    if (thread_ && running_.isAt())
        thread_->post([file = cmosFile()](fb::Machine &m) { m.setCmosFile(file); });
    setCurrentFile(configFile_);
    updateUi();
    return true;
}

void MainWindow::editSettings()
{
    SettingsDialog dialog(config_, this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    const EmulatorConfig old = config_;
    config_ = dialog.config();
    setModified(true);
    if (!thread_)
        return;

    thread_->setSpeed(config_.speedPercent);
    if (!sameHardware(running_, config_.machine) && !sameHardware(old.machine, config_.machine)) {
        const auto answer = QMessageBox::question(
            this, tr("Machine Settings"),
            tr("The new hardware settings take effect when the machine is powered on again. "
               "Restart it now? Anything not saved to disk in the machine will be lost."));
        if (answer == QMessageBox::Yes) {
            powerOff();
            powerOn();
            return;
        }
    }
    for (int i = 0; i < running_.floppyDrives; ++i) {
        const fb::FloppyConfig was = running_.floppies[size_t(i)];
        const fb::FloppyConfig now = config_.machine.floppies[size_t(i)];
        if (driveChanges(running_, config_.machine, i)
            || (was.image == now.image && was.writeProtect == now.writeProtect))
            continue;
        if (now.image.empty()) {
            if (!was.image.empty())
                ejectFloppy(i);
            setFloppy(i, {}, now.writeProtect);
        } else if (!insertFloppyImage(i, fromPath(now.image), now.writeProtect)) {
            setFloppy(i, was.image, was.writeProtect);  // which is still in there
        }
    }
    if (running_.hasCdrom() && config_.machine.hasCdrom() && running_.cdrom.image != config_.machine.cdrom.image) {
        const std::filesystem::path was = running_.cdrom.image;
        if (config_.machine.cdrom.image.empty())
            ejectCd();
        else if (!insertCdImage(fromPath(config_.machine.cdrom.image)))
            setCd(was);
    }
    updateUi();
}

// ---------------------------------------------------------------------------
// Running the machine
// ---------------------------------------------------------------------------

bool MainWindow::powerOn()
{
    if (thread_)
        return true;
    fb::SystemRoms roms = findRoms(config_.machine, true);
    if (!roms.ok()) {
        QStringList missing;
        for (const std::string &rom : roms.missing)
            missing << QString::fromStdString(rom);
        QDir().mkpath(userRomFolder());
        QMessageBox::warning(
            this, tr("ROM Images Missing"),
            tr("This machine needs ROM images that were not found:\n\n- %1\n\nIBM's ROMs are copyrighted and "
               "not included with fluxBox. Put your copies in\n%2\nor choose another folder under "
               "Configuration > Settings > ROMs. File names do not matter.")
                .arg(missing.join("\n- "), QDir::toNativeSeparators(userRomFolder())));
        return false;
    }

    fb::MachineConfig hardware = config_.machine;
    if (hardware.isAt())
        hardware.cmosFile = cmosFile();
    auto machine = std::make_unique<fb::Machine>(hardware, std::move(roms));
    QStringList problems;
    for (const std::string &error : machine->diskErrors())
        problems << QString::fromStdString(error);

    running_ = hardware;
    for (int i = 0; i < running_.floppyDrives; ++i)
        if (!machine->floppy(i))  // it was one of the problems
            running_.floppies[size_t(i)].image.clear();
    if (!machine->cd())
        running_.cdrom.image.clear();
    screen_->setMonitor(running_.video, config_.phosphor);
    screen_->setMouseAttached(machine->hasMouse());
    screen_->showFrame(machine->video().frame());
    thread_ = std::make_unique<EmulatorThread>(
        std::move(machine), [this](const std::vector<int16_t> &samples) { audio_->write(samples); });
    thread_->setSpeed(config_.speedPercent);
    connect(thread_.get(), &EmulatorThread::frameReady, this, [this] {
        if (thread_)
            screen_->showFrame(thread_->frame());
    });
    connect(thread_.get(), &EmulatorThread::speedMeasured, this, [this](double percent) {
        if (thread_ && !thread_->isPaused())
            speedLabel_->setText(tr("%1%").arg(qRound(percent)));
    });
    connect(thread_.get(), &EmulatorThread::diskActivity, this, &MainWindow::showDiskActivity);
    thread_->start();
    updateUi();
    screen_->setFocus();

    if (!problems.isEmpty())
        QMessageBox::warning(this, tr("Machine Problem"),
                             tr("The machine started, but not everything could be attached:\n\n%1").arg(problems.join("\n\n")));
    return true;
}

// The battery-backed setup memory lives next to the configuration, if that has a name.
std::filesystem::path MainWindow::cmosFile() const
{
    if (configFile_.isEmpty())
        return {};
    const QFileInfo file(configFile_);
    return toPath(file.dir().filePath(file.completeBaseName() + ".nvr"));
}

void MainWindow::powerOff()
{
    typingTimer_->stop();
    typing_.clear();
    screen_->setMouseAttached(false);
    thread_.reset();
    pause_->setChecked(false);
    showDiskActivity(0);
    updateUi();
}

void MainWindow::reset()
{
    if (!thread_)
        return;
    pause_->setChecked(false);
    thread_->post([](fb::Machine &m) { m.reset(); });
}

// Presses keys together and lets go of them a moment later.
void MainWindow::sendKeys(const std::vector<uint16_t> &scancodes)
{
    if (!thread_)
        return;
    auto send = [this, scancodes](bool pressed) {
        if (thread_)
            thread_->post([scancodes, pressed](fb::Machine &m) {
                for (uint16_t code : scancodes)
                    m.key(code, pressed);
            });
    };
    send(true);
    QTimer::singleShot(100, this, [send] { send(false); });
}

void MainWindow::setSpeed(int percent)
{
    config_.speedPercent = percent;
    if (thread_)
        thread_->setSpeed(percent);
    setModified(true);
}

void MainWindow::pasteText()
{
    // A text that is still being typed comes first.
    typing_ += QApplication::clipboard()->text().remove('\r').toLatin1();
    if (!typingTimer_->isActive())
        typingTimer_->start();
}

void MainWindow::typeNext()
{
    if (!thread_ || typing_.isEmpty()) {
        typingTimer_->stop();
        return;
    }
    if (thread_->isPaused())  // the keyboard itself only remembers a few keys
        return;
    const fb::AsciiKey key = fb::asciiKey(typing_.front());
    typing_.remove(0, 1);
    if (!key.scancode)
        return;
    thread_->post([key](fb::Machine &m) {
        if (key.shift) m.key(0x2A, true);
        m.key(key.scancode, true);
        m.key(key.scancode, false);
        if (key.shift) m.key(0x2A, false);
    });
}

// ---------------------------------------------------------------------------
// Floppies
// ---------------------------------------------------------------------------

void MainWindow::insertFloppy(int drive)
{
    const fb::FloppyConfig &disk = shownMachine().floppies[size_t(drive)];
    const QString file = QFileDialog::getOpenFileName(this, tr("Insert Floppy in Drive %1").arg(QChar('A' + drive)),
                                                      fromPath(disk.image), diskFilter());
    if (!file.isEmpty())
        insertFloppyImage(drive, file, disk.writeProtect);
}

// False, after telling the user why, if the image does not go into the drive.
bool MainWindow::insertFloppyImage(int drive, const QString &file, bool writeProtect)
{
    if (drive >= shownMachine().floppyDrives) {
        QMessageBox::warning(this, tr("Insert Floppy"),
                             tr("This machine has no floppy drive. Configuration > Settings > Disks can add one."));
        return false;
    }
    // Open it here first so that a bad image is reported straight away.
    std::string error;
    if (!fb::DiskImage::openFloppy(toPath(file), true, error, shownMachine().floppyType(drive))) {
        QMessageBox::warning(this, tr("Insert Floppy"),
                             tr("%1 cannot be used.\n\n%2")
                                 .arg(QFileInfo(file).fileName(), QString::fromStdString(error)));
        return false;
    }
    if (thread_)
        thread_->post([drive, writeProtect, image = toPath(file)](fb::Machine &m) {
            std::string ignored;
            m.insertFloppy(drive, image, writeProtect, ignored);
        });
    setFloppy(drive, toPath(file), writeProtect);
    updateUi();
    return true;
}

void MainWindow::ejectFloppy(int drive)
{
    if (thread_)
        thread_->post([drive](fb::Machine &m) { m.ejectFloppy(drive); });
    setFloppy(drive, {}, shownMachine().floppies[size_t(drive)].writeProtect);
    updateUi();
}

// Notes what is in a drive. If the settings put another drive in its place, theirs
// keeps the disk chosen for it.
void MainWindow::setFloppy(int drive, const std::filesystem::path &image, bool writeProtect)
{
    auto note = [&](fb::MachineConfig &m) {
        fb::FloppyConfig &disk = m.floppies[size_t(drive)];
        const bool changes = disk.image != image || disk.writeProtect != writeProtect;
        disk.image = image;
        disk.writeProtect = writeProtect;
        return changes;
    };
    if (thread_)
        note(running_);
    if ((!thread_ || !driveChanges(running_, config_.machine, drive)) && note(config_.machine))
        setModified(true);
}

void MainWindow::setWriteProtect(int drive, bool on)
{
    const std::filesystem::path image = shownMachine().floppies[size_t(drive)].image;
    if (image.empty())
        setFloppy(drive, {}, on);
    else if (!insertFloppyImage(drive, fromPath(image), on))
        updateUi();  // takes back the check mark
}

// ---------------------------------------------------------------------------
// CDs
// ---------------------------------------------------------------------------

void MainWindow::insertCd()
{
    const QString file = QFileDialog::getOpenFileName(this, tr("Insert CD"), fromPath(shownMachine().cdrom.image), cdFilter());
    if (!file.isEmpty())
        insertCdImage(file);
}

// False, after telling the user why, if the image does not go into the drive.
bool MainWindow::insertCdImage(const QString &file)
{
    if (!shownMachine().hasCdrom()) {
        QMessageBox::warning(this, tr("Insert CD"),
                             shownMachine().isAt()
                                 ? tr("This machine has no CD-ROM drive. Configuration > Settings > Disks can add one.")
                                 : tr("This machine cannot have a CD-ROM drive. It takes a 286 or a later processor."));
        return false;
    }
    std::string error;
    if (!fb::CdImage::open(toPath(file), error)) {
        QMessageBox::warning(this, tr("Insert CD"),
                             tr("%1 cannot be used.\n\n%2")
                                 .arg(QFileInfo(file).fileName(), QString::fromStdString(error)));
        return false;
    }
    if (thread_)
        thread_->post([image = toPath(file)](fb::Machine &m) {
            std::string ignored;
            m.insertCd(image, ignored);
        });
    setCd(toPath(file));
    updateUi();
    return true;
}

void MainWindow::ejectCd()
{
    if (thread_)
        thread_->post([](fb::Machine &m) { m.ejectCd(); });
    setCd({});
    updateUi();
}

// Notes what is in the drive. Settings that take the drive out keep the disc chosen for it.
void MainWindow::setCd(const std::filesystem::path &image)
{
    if (thread_)
        running_.cdrom.image = image;
    if ((!thread_ || config_.machine.hasCdrom()) && config_.machine.cdrom.image != image) {
        config_.machine.cdrom.image = image;
        setModified(true);
    }
}

// ---------------------------------------------------------------------------
// View
// ---------------------------------------------------------------------------

void MainWindow::saveScreenshot()
{
    const QImage image = screen_->image();
    const QString file = QFileDialog::getSaveFileName(this, tr("Save Screenshot"), "screenshot.png",
                                                      tr("PNG images (*.png)"));
    if (!file.isEmpty() && !image.save(file))
        QMessageBox::warning(this, tr("Save Screenshot"), tr("The screenshot could not be saved."));
}

void MainWindow::setFullScreen(bool on)
{
    menuBar()->setVisible(!on);
    statusBar()->setVisible(!on);
    for (QToolBar *bar : findChildren<QToolBar *>())
        bar->setVisible(!on);
    setWindowState(on ? windowState() | Qt::WindowFullScreen : windowState() & ~Qt::WindowFullScreen);
    screen_->setFocus();
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    if (!confirmDiscard()) {
        event->ignore();
        return;
    }
    if (!isFullScreen())
        QSettings().setValue("windowGeometry", saveGeometry());
    powerOff();
    event->accept();
}
