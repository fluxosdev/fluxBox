// Edits an EmulatorConfig.
#pragma once

#include "config_file.h"

#include <QDialog>

#include <array>

class QCheckBox;
class QComboBox;
class QDialogButtonBox;
class QLabel;
class QLineEdit;
class QSpinBox;

class SettingsDialog : public QDialog {
    Q_OBJECT

public:
    explicit SettingsDialog(const EmulatorConfig &config, QWidget *parent = nullptr);

    EmulatorConfig config() const;

    // Puts the choice of a file dialog into a field, as if it had been typed.
    static void setChosenPath(QLineEdit *edit, const QString &file);

private:
    struct FloppyRow {
        QLineEdit *path;
        QComboBox *type;
        QCheckBox *protect;
        QWidget *container;
    };
    struct HardDiskRow {
        QLineEdit *path;
        QSpinBox *cylinders, *heads, *sectors;
    };
    struct SerialRow {
        QComboBox *device;
        QLineEdit *file;
        QWidget *fileRow;
    };

    QWidget *createSystemPage();
    QWidget *createDisksPage();
    QWidget *createPortsPage();
    QWidget *createSoundPage();
    QWidget *createNetworkPage();
    QWidget *createRomsPage();
    QWidget *pathRow(QLineEdit *edit, const QString &title, const QString &filter, bool folder = false,
                     QWidget *extra = nullptr, bool save = false);
    void fillBiosList(fb::BiosVersion preferred);
    void fillRamList(int preferredKb);
    void fillCpuList(int preferredMhz);
    void fillNetworkIrqList(int preferred);
    void refresh(bool rescanRoms = false);

    fb::MachineType machine() const;
    fb::BiosVersion bios() const;

    QComboBox *machine_, *bios_, *cpu_, *ram_, *video_, *phosphor_, *speed_, *floppyCount_, *soundPort_, *soundIrq_,
        *networkPort_, *networkIrq_;
    QCheckBox *fpu_, *recompiler_, *ps2Mouse_, *soundBlaster_, *network_, *networkConnected_, *cdrom_;
    QLineEdit *customBios_, *customVideoBios_, *romFolder_, *cdImage_;
    std::filesystem::path searchedFolder_;  // the ROM folder without what is still being typed
    std::array<FloppyRow, 2> floppies_;
    std::array<HardDiskRow, 2> hardDisks_;
    std::array<SerialRow, 2> serial_;
    QLabel *romStatus_, *issues_;
    QDialogButtonBox *buttons_;
};
