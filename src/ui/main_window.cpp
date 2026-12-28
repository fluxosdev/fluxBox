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

bool sameHardware(const fb::MachineConfig &a, const fb::MachineConfig &b)
{
    auto sameDisk = [](const fb::HardDiskConfig &x, const fb::HardDiskConfig &y) {
        return x.image == y.image && x.cylinders == y.cylinders && x.heads == y.heads
               && x.sectors == y.sectors;
    };
    auto samePort = [](const fb::SerialConfig &x, const fb::SerialConfig &y) {
        return x.type == y.type && x.file == y.file;
    };
    return a.machine == b.machine && a.bios == b.bios && a.customBios == b.customBios && a.ramKb == b.ramKb
           && a.cpuMhz == b.cpuMhz && a.fpu == b.fpu && a.video == b.video && a.customVideoBios == b.customVideoBios
           && a.floppyDrives == b.floppyDrives && a.floppyType(0) == b.floppyType(0)
           && a.floppyType(1) == b.floppyType(1) && a.romDirectory == b.romDirectory
           && samePort(a.serial[0], b.serial[0]) && samePort(a.serial[1], b.serial[1])
           && sameDisk(a.hardDisks[0], b.hardDisks[0]) && sameDisk(a.hardDisks[1], b.hardDisks[1]);
}

} // namespace

MainWindow::MainWindow() : audio_(std::make_unique<AudioOutput>())
{
    screen_ = new ScreenWidget;
    setCentralWidget(screen_);
    createActions();
    createStatusBar();

    connect(screen_, &ScreenWidget::keyChanged, this, [this](uint8_t code, bool pressed) {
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
        } else {
            insertFloppyImage(0, file);
        }
    });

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
                                     &MainWindow::sendCtrlAltDel);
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
    QAction *mute = machine->addAction(tr("M&ute Speaker"));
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
    const QString names[] = {tr("A:"), tr("B:"), tr("HD")};
    for (int i = 0; i < 3; ++i) {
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
    for (int i = 0; i < 3; ++i)
        lights_[i]->setStyleSheet(drives & (1 << i) ? "background: #d03030; color: white;" : QString());
    if (drives)
        lightTimer_->start();
}

void MainWindow::updateUi()
{
    const bool on = thread_ != nullptr;
    const fb::MachineConfig &m = config_.machine;

    power_->setText(on ? tr("Power &Off") : tr("Power &On"));
    for (QAction *a : {reset_, pause_, ctrlAltDel_, paste_, screenshot_})
        a->setEnabled(on);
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
    lights_[2]->setVisible(m.hasHardDisk());

    const QString names[] = {tr("IBM PC"), tr("IBM PC/XT"), tr("XT clone"), tr("IBM PC/AT"), tr("Generic 286"),
                             tr("Generic 386")};
    const QString adapters[] = {tr("MDA"), tr("CGA"), tr("EGA"), tr("VGA")};
    QString name = names[int(m.machine)];
    if (m.isAt())
        name = tr("%1, %2 MHz").arg(name).arg(m.clockMhz());
    if (m.fpu)
        name += QStringLiteral(", ") + m.fpuName();
    machineLabel_->setText(tr("%1, %2 KB, %3").arg(name).arg(m.ramKb).arg(adapters[int(m.video)]));
    if (!on || pause_->isChecked())
        speedLabel_->setText(on ? tr("Paused") : tr("Off"));
    if (!on)
        screen_->showMessage(tr("The machine is off.\n\nMachine > Power On starts it. "
                                "Configuration > Settings changes the hardware."));
    screen_->setMonitor(on ? runningVideo_ : m.video, config_.phosphor);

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
    if (!sameHardware(old.machine, config_.machine)) {
        const auto answer = QMessageBox::question(
            this, tr("Machine Settings"),
            tr("The new hardware settings take effect when the machine is powered on again. "
               "Restart it now? Anything not saved to disk in the machine will be lost."));
        if (answer == QMessageBox::Yes) {
            powerOff();
            powerOn();
        }
        return;
    }
    for (int i = 0; i < config_.machine.floppyDrives; ++i) {
        const fb::FloppyConfig &was = old.machine.floppies[size_t(i)];
        const fb::FloppyConfig &now = config_.machine.floppies[size_t(i)];
        if (was.image == now.image && was.writeProtect == now.writeProtect)
            continue;
        if (now.image.empty())
            ejectFloppy(i);
        else
            insertFloppyImage(i, fromPath(now.image));
    }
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
    if (hardware.isAt() && !configFile_.isEmpty()) {
        // The battery-backed setup memory lives next to the configuration.
        const QFileInfo file(configFile_);
        hardware.cmosFile = toPath(file.dir().filePath(file.completeBaseName() + ".nvr"));
    }
    auto machine = std::make_unique<fb::Machine>(hardware, std::move(roms));
    QStringList problems;
    for (const std::string &error : machine->diskErrors())
        problems << QString::fromStdString(error);

    runningVideo_ = config_.machine.video;
    screen_->setMonitor(runningVideo_, config_.phosphor);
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

void MainWindow::powerOff()
{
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

void MainWindow::sendCtrlAltDel()
{
    if (!thread_)
        return;
    auto send = [this](bool pressed) {
        if (thread_)
            thread_->post([pressed](fb::Machine &m) {
                for (uint8_t code : {0x1D, 0x38, 0x53})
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
    // The BIOS buffers only 15 keys, so feed characters at a pace it can take.
    auto *timer = new QTimer(thread_.get());
    const QByteArray text = QApplication::clipboard()->text().remove('\r').toLatin1();
    connect(timer, &QTimer::timeout, timer, [this, timer, text, i = 0]() mutable {
        if (i >= text.size()) {
            timer->deleteLater();
            return;
        }
        const fb::AsciiKey key = fb::asciiKey(text[i++]);
        if (!key.scancode)
            return;
        thread_->post([key](fb::Machine &m) {
            if (key.shift) m.key(0x2A, true);
            m.key(key.scancode, true);
            m.key(key.scancode, false);
            if (key.shift) m.key(0x2A, false);
        });
    });
    timer->start(60);
}

// ---------------------------------------------------------------------------
// Floppies
// ---------------------------------------------------------------------------

void MainWindow::insertFloppy(int drive)
{
    const QString current = fromPath(config_.machine.floppies[size_t(drive)].image);
    const QString file = QFileDialog::getOpenFileName(this, tr("Insert Floppy in Drive %1").arg(QChar('A' + drive)),
                                                      current, diskFilter());
    if (!file.isEmpty())
        insertFloppyImage(drive, file);
}

void MainWindow::insertFloppyImage(int drive, const QString &file)
{
    fb::FloppyConfig &slot = config_.machine.floppies[size_t(drive)];
    // Open it here first so that a bad image is reported straight away.
    std::string error;
    if (!fb::DiskImage::openFloppy(toPath(file), true, error, config_.machine.floppyType(drive))) {
        QMessageBox::warning(this, tr("Insert Floppy"),
                             tr("%1 cannot be used.\n\n%2")
                                 .arg(QFileInfo(file).fileName(), QString::fromStdString(error)));
        return;
    }
    slot.image = toPath(file);
    if (thread_)
        thread_->post([drive, slot](fb::Machine &m) {
            std::string ignored;
            m.insertFloppy(drive, slot.image, slot.writeProtect, ignored);
        });
    updateUi();
}

void MainWindow::ejectFloppy(int drive)
{
    config_.machine.floppies[size_t(drive)].image.clear();
    if (thread_)
        thread_->post([drive](fb::Machine &m) { m.ejectFloppy(drive); });
    updateUi();
}

void MainWindow::setWriteProtect(int drive, bool on)
{
    fb::FloppyConfig &slot = config_.machine.floppies[size_t(drive)];
    slot.writeProtect = on;
    if (!slot.image.empty())
        insertFloppyImage(drive, fromPath(slot.image));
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
