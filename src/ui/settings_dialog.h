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

private:
    struct FloppyRow {
        QLineEdit *path;
        QCheckBox *protect;
        QWidget *container;
    };
    struct HardDiskRow {
        QLineEdit *path;
        QSpinBox *cylinders, *heads;
    };

    QWidget *createSystemPage();
    QWidget *createDisksPage();
    QWidget *createRomsPage();
    QWidget *pathRow(QLineEdit *edit, const QString &title, const QString &filter, bool folder = false,
                     QWidget *extra = nullptr);
    void fillBiosList(fb::BiosVersion preferred);
    void fillRamList(int preferredKb);
    void refresh(bool rescanRoms = false);

    fb::MachineType machine() const;
    fb::BiosVersion bios() const;

    QComboBox *machine_, *bios_, *ram_, *video_, *phosphor_, *speed_, *floppyCount_;
    QLineEdit *customBios_, *romFolder_;
    std::array<FloppyRow, 2> floppies_;
    std::array<HardDiskRow, 2> hardDisks_;
    QLabel *romStatus_, *issues_;
    QDialogButtonBox *buttons_;
};
