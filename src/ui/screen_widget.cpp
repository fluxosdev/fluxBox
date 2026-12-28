#include "screen_widget.h"

#include "keymap.h"

#include <QDragEnterEvent>
#include <QCursor>
#include <QKeyEvent>
#include <QMimeData>
#include <QMouseEvent>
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
    if (type == fb::VideoType::Vga) {
        palette_.clear();  // the adapter makes the colours itself
    } else if (type == fb::VideoType::Ega) {
        // The 5154: two lines for each colour, worth two thirds and one third.
        palette_.clear();
        for (int p = 0; p < 64; ++p) {
            auto level = [p](int bit) { return (p >> bit & 1) * 0xAA + (p >> (bit + 3) & 1) * 0x55; };
            palette_ << qRgb(level(2), level(1), level(0));
        }
    } else if (type == fb::VideoType::Cga) {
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
    if (image_.format() == QImage::Format_Indexed8 && !palette_.isEmpty())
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
    const bool rgb = !frame.rgb.empty();
    if (frame.width <= 0 || (!rgb && frame.pixels.empty()))
        return;
    const QImage::Format format = rgb ? QImage::Format_RGB32 : QImage::Format_Indexed8;
    if (image_.width() != frame.width || image_.height() != frame.height || image_.format() != format) {
        image_ = QImage(frame.width, frame.height, format);
        if (!rgb)
            image_.setColorTable(palette_);
    }
    const size_t width = size_t(frame.width);
    for (int y = 0; y < frame.height; ++y) {
        const size_t at = size_t(y) * width;
        if (!rgb) {
            std::memcpy(image_.scanLine(y), &frame.pixels[at], width);
            continue;
        }
        QRgb *const line = reinterpret_cast<QRgb *>(image_.scanLine(y));
        for (size_t x = 0; x < width; ++x)
            line[x] = 0xFF000000u | frame.rgb[at + x];
    }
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
    // All the monitors have a 4:3 tube.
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
    // Claim everything the emulated keyboard has before menu shortcuts see it.
    if (event->type() == QEvent::ShortcutOverride) {
        if (pcScancode(*static_cast<QKeyEvent *>(event))) {
            event->accept();
            return true;
        }
    }
    return QWidget::event(event);
}

void ScreenWidget::keyPressEvent(QKeyEvent *event)
{
    const uint16_t code = pcScancode(*event);
    if (!code) {
        QWidget::keyPressEvent(event);
        return;
    }
    // Host auto-repeat stands in for the emulated keyboard's own typematic repeat.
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
    const uint16_t code = *it;
    down_.erase(it);
    emit keyChanged(code, false);
}

void ScreenWidget::releaseAllKeys()
{
    for (uint16_t code : std::as_const(down_))
        emit keyChanged(code, false);
    down_.clear();
}

void ScreenWidget::focusOutEvent(QFocusEvent *event)
{
    releaseAllKeys();
    setMouseCaptured(false);
    QWidget::focusOutEvent(event);
}

// ---------------------------------------------------------------------------
// Mouse
// ---------------------------------------------------------------------------

void ScreenWidget::setMouseAttached(bool attached)
{
    mouseAttached_ = attached;
    if (!attached)
        setMouseCaptured(false);
}

void ScreenWidget::setMouseCaptured(bool on)
{
    if (on == captured_ || (on && !mouseAttached_))
        return;
    captured_ = on;
    if (on) {
        grabMouse(Qt::BlankCursor);
        setMouseTracking(true);
        QCursor::setPos(mapToGlobal(rect().center()));
    } else {
        setMouseTracking(false);
        releaseMouse();
        emit mouseMoved(0, 0, 0);  // let go of any button
    }
    emit mouseCaptureChanged(on);
}

void ScreenWidget::sendMouse(const QMouseEvent &event)
{
    // The pointer is put back in the middle after every move, so it never runs
    // into the edge of the screen. That causes one more event, with no motion.
    const QPoint centre = mapToGlobal(rect().center());
    const QPoint moved = event.globalPosition().toPoint() - centre;
    if (!moved.isNull())
        QCursor::setPos(centre);
    else if (event.type() == QEvent::MouseMove)
        return;
    emit mouseMoved(moved.x(), moved.y(),
                    (event.buttons() & Qt::LeftButton ? 1 : 0) | (event.buttons() & Qt::RightButton ? 2 : 0));
}

void ScreenWidget::mousePressEvent(QMouseEvent *event)
{
    if (!captured_) {
        if (event->button() == Qt::LeftButton)
            setMouseCaptured(true);
        return;
    }
    if (event->button() == Qt::MiddleButton)
        setMouseCaptured(false);
    else
        sendMouse(*event);
}

void ScreenWidget::mouseReleaseEvent(QMouseEvent *event)
{
    if (captured_)
        sendMouse(*event);
}

void ScreenWidget::mouseMoveEvent(QMouseEvent *event)
{
    if (captured_)
        sendMouse(*event);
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
