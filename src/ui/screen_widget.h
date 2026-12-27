// Shows the emulated monitor and captures the keyboard for the machine.
#pragma once

#include "core/config.h"
#include "core/video.h"

#include <QHash>
#include <QImage>
#include <QWidget>

class ScreenWidget : public QWidget {
    Q_OBJECT

public:
    explicit ScreenWidget(QWidget *parent = nullptr);

    void setMonitor(fb::VideoType type, const QString &phosphor);
    void setSmoothScaling(bool on);
    void showFrame(const fb::Frame &frame);
    void showMessage(const QString &message);  // instead of a picture
    QImage image() const { return image_; }

    QSize sizeHint() const override { return {960, 720}; }
    QSize minimumSizeHint() const override { return {320, 240}; }

    void releaseAllKeys();

signals:
    void keyChanged(uint8_t scancode, bool pressed);
    void fileDropped(const QString &path);

protected:
    bool event(QEvent *event) override;
    void paintEvent(QPaintEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void keyReleaseEvent(QKeyEvent *event) override;
    void focusOutEvent(QFocusEvent *event) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    bool focusNextPrevChild(bool) override { return false; }  // Tab goes to the machine

private:
    static quint32 keyIdentity(const QKeyEvent &event);

    QImage image_;
    QList<QRgb> palette_;
    QString message_;
    QHash<quint32, uint8_t> down_;
    bool smooth_ = true;
};
