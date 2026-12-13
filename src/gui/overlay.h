#pragma once

#include <QElapsedTimer>
#include <QPixmap>
#include <QTimer>
#include <QVariantAnimation>
#include <QWidget>

#include <array>

namespace LayerShellQt {
class Window;
}

// The small floating pill: live waveform while recording, a soft wave while the
// last phrases are recognised, a short message otherwise. Never takes keyboard focus.
// Drag it to move; click to stop, right-click to cancel while Cancel is available.
class Overlay : public QWidget
{
    Q_OBJECT
public:
    explicit Overlay(QWidget *parent = nullptr);

    void showRecording();
    void showBusy();
    void showMessage(const QString &text, bool error = false);
    void dismiss();
    void hideNow();

    // A plain Wayland window (GNOME without XWayland, compositors without layer-shell): the
    // compositor focuses it, so it must be gone before keys are sent to the user's window.
    bool takesFocus() const { return m_takesFocus; }

    void pushLevel(float level);
    void resetPosition();
    void setScale(qreal scale);
    void setKeepIndicatorOpen(bool open);
    void setHasPasted(bool pasted);
    void setPaused(bool paused);
    void setHoldActive(bool active);

Q_SIGNALS:
    void clicked();
    void cancelRequested();
    void pauseToggled();
    void doneRequested();

protected:
    void paintEvent(QPaintEvent *event) override;
    void changeEvent(QEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void leaveEvent(QEvent *event) override;

private:
    enum class Mode { Recording, Busy, Message };
    enum class Button { None, Pause, Done, Close };
    static constexpr int BarCount = 32;
    static constexpr int BarPeriodMs = 45;

    void appear();
    void advance();
    void tick();
    void requestNextFrame();
    QScreen *targetScreen() const;
    QPoint topLeftFor(QPointF fraction) const;
    void place(QPoint topLeft);
    QSize pillSize() const;
    QSizeF pillLogicalSize() const;
    QSize pillWindowSize() const;
    QPointF logicalPoint(const QPointF &pos) const;
    bool cancelVisible() const;
    bool buttonVisible(Button button) const;
    QPointF buttonCenter(Button button) const;
    QRectF buttonRect(Button button) const;
    Button buttonAt(const QPointF &logical) const;
    qint64 activeMs() const;
    void beginGrab();
    void endGrab();
    void rebuildBackground();
    void paintWave(QPainter &p, const QRectF &area);

    Mode m_mode = Mode::Recording;
    LayerShellQt::Window *m_layer = nullptr;
    bool m_canPosition = true;
    bool m_takesFocus = false;
    bool m_vsync = false;
    bool m_framesActive = false;
    bool m_holdActive = false;
    bool m_keepOpen = false;
    bool m_hasPasted = false;
    qreal m_scale = 1.0;

    QPixmap m_background; // shadow, fill and edge, rebuilt only when the palette or scale changes
    QTimer m_frame;
    QTimer m_messageTimer;
    QElapsedTimer m_clock;     // drives animations
    QElapsedTimer m_recording; // drives the timer label
    QVariantAnimation m_fade;
    qreal m_opacity = 0.0;
    bool m_paused = false;
    qint64 m_pausedAt = 0;
    qint64 m_pausedTotal = 0;

    std::array<float, BarCount> m_bars{}; // newest first
    float m_pending = 0.f;                // loudest level since the last bar
    qint64 m_lastBar = 0;
    qint64 m_lastAdvance = 0;

    QString m_message;
    bool m_error = false;

    QPoint m_topLeft;
    QPoint m_pressPos;
    bool m_pressed = false;
    bool m_dragged = false;
    Button m_hoveredButton = Button::None;
    Button m_pressedButton = Button::None;
    // While dragging with layer-shell the surface covers the screen and the pill is painted at
    // m_topLeft: pointer coordinates are then screen coordinates and nothing depends on when the
    // compositor applies a move. Moving a small surface by margins made every event relative to a
    // surface that had not moved yet, which showed as jitter.
    bool m_grabbing = false;
    QElapsedTimer m_grabClock;
};
