// Dialogs that create blank disk images.
#pragma once

#include "core/disk_image.h"

#include <QString>

class QWidget;

// Both return the new image's path, or an empty string if cancelled.
QString createFloppyImage(QWidget *parent);
QString createHardDiskImage(QWidget *parent, fb::DiskGeometry *geometry = nullptr);
