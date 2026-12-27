#include "screen_widget.h"

#include "keymap.h"

#include <QDragEnterEvent>
#include <QKeyEvent>
#include <QMimeData>
#include <QPainter>

#include <cstring>

ScreenWidget::ScreenWidget(QWidget *parent) : QWidget(parent)
{
    setFocusPolicy(Qt::StrongFocus);
    setAcceptDrops(true);
    setAttribute(Qt::WA_OpaquePaintEvent);
    setAttribute(Qt::WA_InputMethodEnabled, false);
    setMonitor(fb::VideoType::Cga, {});
}

void ScreenWidget::setMonitor(fb::VideoType type, const QString &phosphor)
{
    if (type == fb::VideoType::Cga) {
        // The 5153 colour display, which turns dark yellow into brown.
        palette_ = {0xFF000000, 0xFF0000AA, 0xFF00AA00, 0xFF00AAAA, 0xFFAA0000, 0xFFAA00AA,
                    0xFFAA5500, 0xFFAAAAAA, 0xFF555555, 0xFF5555FF, 0xFF55FF55, 0xFF55FFFF,
                    0xFFFF5555, 0xFFFF55FF, 0xFFFFFF55, 0xFFFFFFFF};
    } else if (phosphor == QLatin1String("amber")) {
        palette_ = {0xFF000000, 0xFFC07800, 0xFFFFB428};
    } else if (phosphor == QLatin1String("white")) {
        palette_ = {0xFF000000, 0xFFAFB3B0, 0xFFFDFFFE};
    } else {
        palette_ = {0xFF000000, 0xFF1EB44B, 0xFF64FF8C};
    }
    if (!image_.isNull())
        image_.setColorTable(palette_);
    update();
}

void ScreenWidget::setSmoothScaling(bool on)
{
    smooth_ = on;
    update();
}

void ScreenWidget::showFrame(const fb::Frame &frame)
{
    if (frame.width <= 0 || frame.pixels.empty())
        return;
    if (image_.width() != frame.width || image_.height() != frame.height) {
        image_ = QImage(frame.width, frame.height, QImage::Format_Indexed8);
        image_.setColorTable(palette_);
    }
    for (int y = 0; y < frame.height; ++y)
        std::memcpy(image_.scanLine(y), &frame.pixels[size_t(y) * size_t(frame.width)], size_t(frame.width));
    message_.clear();
    update();
}

void ScreenWidget::showMessage(const QString &message)
{
    image_ = {};
    message_ = message;
    update();
}

void ScreenWidget::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.fillRect(rect(), Qt::black);
    if (image_.isNull()) {
        p.setPen(QColor(0xBB, 0xBB, 0xBB));
        p.drawText(rect().adjusted(24, 24, -24, -24), Qt::AlignCenter | Qt::TextWordWrap, message_);
        return;
    }
    // Both monitors have a 4:3 tube.
    QSize size(4, 3);
    size.scale(rect().size(), Qt::KeepAspectRatio);
    QRect target(QPoint(0, 0), size);
    target.moveCenter(rect().center());

    if (!smooth_) {
        p.drawImage(target, image_);
        return;
    }
    // Enlarge by whole pixels first so that smoothing only softens edges.
    const qreal ratio = devicePixelRatioF();
    const int sx = qMax(1, qRound(target.width() * ratio / image_.width()));
    const int sy = qMax(1, qRound(target.height() * ratio / image_.height()));
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    p.drawImage(target, image_.convertToFormat(QImage::Format_RGB32)
                            .scaled(image_.width() * sx, image_.height() * sy));
}

// ---------------------------------------------------------------------------
// Keyboard
// ---------------------------------------------------------------------------

quint32 ScreenWidget::keyIdentity(const QKeyEvent &event)
{
    // Release events can carry a different Qt key than the press did (Shift
    // changed meanwhile), so identify keys by their position when possible.
    return event.nativeScanCode() ? event.nativeScanCode() : 0x10000u | quint32(event.key());
}

bool ScreenWidget::event(QEvent *event)
{
    // Claim everything the XT keyboard has before menu shortcuts see it.
    if (event->type() == QEvent::ShortcutOverride) {
        if (xtScancode(*static_cast<QKeyEvent *>(event))) {
            event->accept();
            return true;
        }
    }
    return QWidget::event(event);
}

void ScreenWidget::keyPressEvent(QKeyEvent *event)
{
    const uint8_t code = xtScancode(*event);
    if (!code) {
        QWidget::keyPressEvent(event);
        return;
    }
    // Host auto-repeat stands in for the XT keyboard's own typematic repeat.
    down_[keyIdentity(*event)] = code;
    emit keyChanged(code, true);
}

void ScreenWidget::keyReleaseEvent(QKeyEvent *event)
{
    if (event->isAutoRepeat())
        return;
    const auto it = down_.find(keyIdentity(*event));
    if (it == down_.end()) {
        QWidget::keyReleaseEvent(event);
        return;
    }
    const uint8_t code = *it;
    down_.erase(it);
    emit keyChanged(code, false);
}

void ScreenWidget::releaseAllKeys()
{
    for (uint8_t code : std::as_const(down_))
        emit keyChanged(code, false);
    down_.clear();
}

void ScreenWidget::focusOutEvent(QFocusEvent *event)
{
    releaseAllKeys();
    QWidget::focusOutEvent(event);
}

// ---------------------------------------------------------------------------
// Drag and drop
// ---------------------------------------------------------------------------

void ScreenWidget::dragEnterEvent(QDragEnterEvent *event)
{
    const QList<QUrl> urls = event->mimeData()->urls();
    if (urls.size() == 1 && urls.first().isLocalFile())
        event->acceptProposedAction();
}

void ScreenWidget::dropEvent(QDropEvent *event)
{
    emit fileDropped(event->mimeData()->urls().value(0).toLocalFile());
}
