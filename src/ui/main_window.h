#pragma once

#include "config_file.h"

#include <QMainWindow>

#include <memory>
#include <vector>

class AudioOutput;
class EmulatorThread;
class QAction;
class QActionGroup;
class QLabel;
class QMenu;
class ScreenWidget;

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    MainWindow();
    ~MainWindow() override;

    bool openConfig(const QString &file);
    void openLastConfig();
    bool powerOn();
    void powerOff();
    bool isPoweredOn() const { return thread_ != nullptr; }
    ScreenWidget *screen() const { return screen_; }

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    void createActions();
    void createStatusBar();

    void newConfig();
    void chooseConfig();
    bool saveConfigAs();
    bool saveCurrentConfig();
    bool confirmDiscard();
    void editSettings();
    void setCurrentFile(const QString &file);
    void setModified(bool modified);
    void updateRecentMenu();

    void reset();
    void sendKeys(const std::vector<uint16_t> &scancodes);
    void pasteText();
    void typeNext();
    void setSpeed(int percent);

    // The machine that the window shows: the running one, or else the configured one.
    const fb::MachineConfig &shownMachine() const { return thread_ ? running_ : config_.machine; }
    std::filesystem::path cmosFile() const;
    void insertFloppy(int drive);
    bool insertFloppyImage(int drive, const QString &file, bool writeProtect);
    void ejectFloppy(int drive);
    void setFloppy(int drive, const std::filesystem::path &image, bool writeProtect);
    void setWriteProtect(int drive, bool on);
    void insertCd();
    bool insertCdImage(const QString &file);
    void ejectCd();
    void setCd(const std::filesystem::path &image);
    void saveScreenshot();
    void setFullScreen(bool on);
    void updateUi();
    void showDiskActivity(int drives);

    EmulatorConfig config_;
    QString configFile_;
    bool modified_ = false;
    // The running machine and the disks in its drives; config_ may already describe
    // what it will be after the next power-on.
    fb::MachineConfig running_;

    ScreenWidget *screen_;
    std::unique_ptr<AudioOutput> audio_;
    std::unique_ptr<EmulatorThread> thread_;

    QAction *power_, *reset_, *pause_, *ctrlAltDel_, *sendF11_, *sendF12_, *paste_, *settings_, *open_, *save_;
    QAction *screenshot_, *fullScreen_, *releaseMouse_;
    QActionGroup *speedGroup_;
    QMenu *recentMenu_;
    QMenu *floppyMenu_[2];
    QMenu *cdMenu_;
    QAction *eject_[2], *protect_[2], *ejectCd_;
    QLabel *machineLabel_, *speedLabel_, *lights_[4];
    QTimer *lightTimer_;
    QTimer *typingTimer_;
    QByteArray typing_;  // clipboard text still to be typed
};
