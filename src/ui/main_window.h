#pragma once

#include "config_file.h"

#include <QMainWindow>

#include <memory>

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
    void sendCtrlAltDel();
    void pasteText();
    void setSpeed(int percent);

    void insertFloppy(int drive);
    void insertFloppyImage(int drive, const QString &file);
    void ejectFloppy(int drive);
    void setWriteProtect(int drive, bool on);
    void saveScreenshot();
    void setFullScreen(bool on);
    void updateUi();
    void showDiskActivity(int drives);

    EmulatorConfig config_;
    QString configFile_;
    bool modified_ = false;
    // Adapter in the running machine; config_ may already name another one.
    fb::VideoType runningVideo_ = fb::VideoType::Cga;

    ScreenWidget *screen_;
    std::unique_ptr<AudioOutput> audio_;
    std::unique_ptr<EmulatorThread> thread_;

    QAction *power_, *reset_, *pause_, *ctrlAltDel_, *paste_, *settings_, *open_, *save_;
    QAction *screenshot_, *fullScreen_, *releaseMouse_;
    QActionGroup *speedGroup_;
    QMenu *recentMenu_;
    QMenu *floppyMenu_[2];
    QAction *eject_[2], *protect_[2];
    QLabel *machineLabel_, *speedLabel_, *lights_[3];
    QTimer *lightTimer_;
};
