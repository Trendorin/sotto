#include "gui/overlay.h"
#include "core/config.h"

#include <QEvent>
#include <QGuiApplication>
#include <QIcon>
#include <QLinearGradient>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QScreen>
#include <QWindow>

#ifdef SOTTO_HAVE_LAYERSHELL
#include <LayerShellQt/Window>
#endif

#include <algorithm>
#include <cmath>

static constexpr int ShadowMargin = 16;
static constexpr int ShadowLayers = 14;
static constexpr QSize PillSize(232, 44);

static qreal channelLuminance(int channel) {
  const qreal value = channel / 255.0;
  return value <= 0.04045 ? value / 12.92
                          : std::pow((value + 0.055) / 1.055, 2.4);
}

static qreal relativeLuminance(const QColor &color) {
  return 0.2126 * channelLuminance(color.red()) +
         0.7152 * channelLuminance(color.green()) +
         0.0722 * channelLuminance(color.blue());
}

static qreal contrastRatio(const QColor &a, const QColor &b) {
  const qreal la = relativeLuminance(a);
  const qreal lb = relativeLuminance(b);
  return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

static QColor mixColor(const QColor &a, const QColor &b, qreal t) {
  return QColor::fromRgbF(a.redF() * (1.0 - t) + b.redF() * t,
                          a.greenF() * (1.0 - t) + b.greenF() * t,
                          a.blueF() * (1.0 - t) + b.blueF() * t);
}

Overlay::Overlay(QWidget *parent)
    : QWidget(parent, Qt::FramelessWindowHint | Qt::Tool |
                          Qt::WindowStaysOnTopHint |
                          Qt::WindowDoesNotAcceptFocus) {
  setAttribute(Qt::WA_TranslucentBackground);
  setAttribute(Qt::WA_ShowWithoutActivating);
  m_scale = Config::overlayScale();
  setFixedSize(pillWindowSize());
  setWindowTitle(QStringLiteral("Sotto"));

  const bool wayland =
      QGuiApplication::platformName() == QLatin1String("wayland");
  // On X11 (and XWayland) keep the window manager out entirely: an
  // override-redirect window is never given the focus, while some window
  // managers still focus a Tool window on map.
  if (QGuiApplication::platformName() == QLatin1String("xcb"))
    setWindowFlag(Qt::X11BypassWindowManagerHint);
#ifdef SOTTO_HAVE_LAYERSHELL
  const bool gnome = qEnvironmentVariable("XDG_CURRENT_DESKTOP")
                         .contains(QLatin1String("GNOME"));
  if (wayland && !gnome) {
    winId(); // create the QWindow so layer-shell can claim it before the first
             // show
    if ((m_layer = LayerShellQt::Window::get(windowHandle()))) {
      m_layer->setLayer(LayerShellQt::Window::LayerOverlay);
      m_layer->setAnchors(
          {LayerShellQt::Window::AnchorTop | LayerShellQt::Window::AnchorLeft});
      m_layer->setKeyboardInteractivity(
          LayerShellQt::Window::KeyboardInteractivityNone);
      m_layer->setExclusiveZone(-1);
      m_layer->setScope(QStringLiteral("sotto"));
    }
  }
#endif
  m_canPosition = m_layer || !wayland;
  m_takesFocus = wayland && !m_layer;
  m_vsync = wayland;

  m_frame.setTimerType(Qt::PreciseTimer);
  m_frame.setInterval(16);
  connect(&m_frame, &QTimer::timeout, this, &Overlay::tick);

  m_messageTimer.setSingleShot(true);
  connect(&m_messageTimer, &QTimer::timeout, this, &Overlay::dismiss);

  m_fade.setEasingCurve(QEasingCurve::OutCubic);
  connect(&m_fade, &QVariantAnimation::valueChanged, this,
          [this](const QVariant &v) {
            m_opacity = v.toReal();
            update();
          });
  connect(&m_fade, &QVariantAnimation::finished, this, [this] {
    if (m_opacity <= 0.0) {
      m_framesActive = false;
      endGrab();
      hide();
      m_frame.stop();
    }
  });
  m_clock.start();
}

void Overlay::showRecording() {
  m_mode = Mode::Recording;
  m_bars.fill(0.f);
  m_pending = 0.f;
  m_lastBar = m_clock.elapsed();
  m_lastAdvance = m_lastBar;
  m_recording.start();
  m_messageTimer.stop();
  appear();
}

void Overlay::showBusy() {
  m_mode = Mode::Busy;
  m_lastAdvance = m_clock.elapsed();
  m_messageTimer.stop();
  appear();
}

void Overlay::showMessage(const QString &text, bool error) {
  m_mode = Mode::Message;
  m_message = text;
  m_error = error;
  appear();
  m_messageTimer.start(error ? 3500 : 2200);
}

void Overlay::dismiss() {
  m_messageTimer.stop();
  if (!isVisible() || (m_fade.state() == QAbstractAnimation::Running &&
                       m_fade.endValue().toReal() == 0.0))
    return;
  m_fade.stop();
  m_fade.setDuration(180);
  m_fade.setStartValue(m_opacity);
  m_fade.setEndValue(0.0);
  m_fade.start();
}

void Overlay::appear() {
  if (!isVisible()) {
    if (!windowHandle())
      winId(); // creates the native window; only some platforms do it in the
               // constructor
    if (windowHandle())
      windowHandle()->setScreen(targetScreen());
    place(topLeftFor(Config::overlayPosition()));
    m_opacity = 0.0;
    show();
  }
  raise(); // an override-redirect window stays under windows raised since it
           // was mapped
  m_lastAdvance = m_clock.elapsed();
  m_framesActive = true;
  if (!m_vsync && !m_frame.isActive())
    m_frame.start();
  m_fade.stop();
  m_fade.setDuration(140);
  m_fade.setStartValue(m_opacity);
  m_fade.setEndValue(1.0);
  m_fade.start();
  update();
}

void Overlay::hideNow() {
  m_messageTimer.stop();
  m_fade.stop();
  m_framesActive = false;
  m_opacity = 0.0;
  endGrab();
  hide();
  m_frame.stop();
}

void Overlay::pushLevel(float level) { m_pending = std::max(m_pending, level); }

void Overlay::resetPosition() {
  if (isVisible())
    place(topLeftFor(Config::overlayPosition()));
}

void Overlay::setScale(qreal scale) {
  scale = std::clamp(scale, 1.0, 3.0);
  if (qFuzzyCompare(scale, m_scale))
    return;

  const bool visible = isVisible();
  if (m_grabbing)
    endGrab();

  QPointF center = Config::overlayPosition();
  if (visible && targetScreen()) {
    const QSize screen = targetScreen()->geometry().size();
    if (screen.width() > 0 && screen.height() > 0) {
      const QSize old = size();
      center = QPointF((m_topLeft.x() + old.width() / 2.0) / screen.width(),
                       (m_topLeft.y() + old.height() / 2.0) / screen.height());
    }
  }

  m_scale = scale;
  m_background = QPixmap();
  setFixedSize(pillWindowSize());
  if (visible) {
    place(topLeftFor(center));
    update();
  }
}

void Overlay::changeEvent(QEvent *event) {
  if (event->type() == QEvent::PaletteChange ||
      event->type() == QEvent::ApplicationPaletteChange)
    m_background = QPixmap();
  QWidget::changeEvent(event);
}

void Overlay::advance() {
  const qint64 now = m_clock.elapsed();
  if (m_mode == Mode::Recording) {
    // Scroll at a constant pace regardless of how the audio arrives.
    while (now - m_lastBar >= BarPeriodMs) {
      std::move_backward(m_bars.begin(), m_bars.end() - 1, m_bars.end());
      m_bars[0] = m_pending;
      m_pending *= 0.35f;
      m_lastBar += BarPeriodMs;
    }
  } else {
    // Time-based decay: 0.88 per 1/60 s, whatever the current frame rate.
    const qreal dt = std::clamp((now - m_lastAdvance) / 1000.0, 0.0, 0.1);
    const qreal decay = std::pow(0.88, dt * 60.0);
    for (float &b : m_bars)
      b *= decay;
  }
  m_lastAdvance = now;
}

void Overlay::tick() {
  advance();
  update();
}

void Overlay::requestNextFrame() {
  if (m_vsync && m_framesActive && isVisible() && windowHandle())
    windowHandle()->requestUpdate();
}

QScreen *Overlay::targetScreen() const {
  return QGuiApplication::primaryScreen();
}

QSizeF Overlay::pillLogicalSize() const {
  return QSizeF(PillSize.width() + 2 * ShadowMargin,
                PillSize.height() + 2 * ShadowMargin);
}

QSize Overlay::pillWindowSize() const {
  const QSizeF logical = pillLogicalSize();
  return QSize(int(std::ceil(logical.width() * m_scale)),
               int(std::ceil(logical.height() * m_scale)));
}

QPoint Overlay::topLeftFor(QPointF fraction) const {
  const QSize screen = targetScreen()->geometry().size();
  const QSize own = pillWindowSize();
  const int x = qRound(fraction.x() * screen.width() - own.width() / 2.0);
  const int y = qRound(fraction.y() * screen.height() - own.height() / 2.0);
  return {std::clamp(x, 0, std::max(0, screen.width() - own.width())),
          std::clamp(y, 0, std::max(0, screen.height() - own.height()))};
}

void Overlay::beginGrab() {
#ifdef SOTTO_HAVE_LAYERSHELL
  if (!m_layer || m_grabbing)
    return;
  m_grabbing = true;
  m_grabClock.start();
  m_layer->setMargins(QMargins());
  setFixedSize(targetScreen()->geometry().size());
#endif
}

void Overlay::endGrab() {
#ifdef SOTTO_HAVE_LAYERSHELL
  if (!m_grabbing)
    return;
  m_grabbing = false;
  m_layer->setMargins(QMargins(m_topLeft.x(), m_topLeft.y(), 0, 0));
  setFixedSize(pillWindowSize());
#endif
}

void Overlay::place(QPoint topLeft) {
  m_topLeft = topLeft;
#ifdef SOTTO_HAVE_LAYERSHELL
  if (m_layer) {
    if (m_grabbing)
      update(); // the pill is painted at m_topLeft inside the big surface
    else
      m_layer->setMargins(QMargins(topLeft.x(), topLeft.y(), 0, 0));
    return;
  }
#endif
  move(targetScreen()->geometry().topLeft() + topLeft);
}

void Overlay::rebuildBackground() {
  const qreal dpr = devicePixelRatioF() * m_scale;
  const QSizeF logical = pillLogicalSize();
  m_background = QPixmap(QSize(int(std::ceil(logical.width() * dpr)),
                               int(std::ceil(logical.height() * dpr))));
  m_background.setDevicePixelRatio(dpr);
  m_background.fill(Qt::transparent);

  QPainter p(&m_background);
  p.setRenderHint(QPainter::Antialiasing);

  const QPalette pal = palette();
  const QRectF pill(QPointF(ShadowMargin, ShadowMargin), QSizeF(PillSize));
  const qreal radius = pill.height() / 2;

  p.setPen(Qt::NoPen);
  for (int i = ShadowLayers; i >= 1; --i) {
    p.setBrush(QColor(0, 0, 0, 8));
    p.drawRoundedRect(pill.adjusted(-i, -i + 2, i, i + 2), radius + i,
                      radius + i);
  }

  QColor bg = pal.color(QPalette::Window);
  bg.setAlpha(248);
  QLinearGradient edge(pill.topLeft(), pill.bottomLeft());
  if (pal.color(QPalette::Window).lightness() < 128) {
    edge.setColorAt(0.0, QColor(255, 255, 255, 77));
    edge.setColorAt(0.55, QColor(255, 255, 255, 10));
    edge.setColorAt(1.0, QColor(0, 0, 0, 97));
  } else {
    edge.setColorAt(0.0, QColor(255, 255, 255, 107));
    edge.setColorAt(0.55, QColor(0, 0, 0, 13));
    edge.setColorAt(1.0, QColor(0, 0, 0, 77));
  }
  p.setBrush(bg);
  p.setPen(QPen(QBrush(edge), 1.25));
  p.drawRoundedRect(pill.adjusted(0.5, 0.5, -0.5, -0.5), radius - 0.5,
                    radius - 0.5);
}

void Overlay::paintEvent(QPaintEvent *) {
  if (m_vsync)
    advance();
  QPainter p(this);
  p.setRenderHint(QPainter::Antialiasing);
  p.setOpacity(m_opacity);
  p.save();
  if (m_grabbing)
    p.translate(m_topLeft);
  p.scale(m_scale, m_scale);

  const qreal dpr = devicePixelRatioF() * m_scale;
  if (m_background.isNull() ||
      !qFuzzyCompare(m_background.devicePixelRatio(), dpr))
    rebuildBackground();
  p.drawPixmap(0, 0, m_background);

  const QPalette pal = palette();
  const QRectF own(QPointF(0, 0), pillLogicalSize());
  const QRectF pill =
      own.adjusted(ShadowMargin, ShadowMargin, -ShadowMargin, -ShadowMargin);
  const QColor accent = pal.color(QPalette::Highlight);
  QColor text = pal.color(QPalette::WindowText);
  const qreal t = m_clock.elapsed() / 1000.0;
  const QPointF badge(pill.left() + 22, pill.center().y());

  if (m_mode == Mode::Message) {
    const QIcon icon =
        QIcon::fromTheme(m_error ? QStringLiteral("dialog-warning")
                                 : QStringLiteral("dialog-information"));
    const QRect iconRect(int(pill.left() + 14), int(pill.center().y() - 8), 16,
                         16);
    icon.paint(&p, iconRect);
    const QRectF textRect = pill.adjusted(40, 0, -16, 0);
    p.setPen(text);
    p.setFont(font());
    p.drawText(textRect, Qt::AlignVCenter | Qt::AlignLeft,
               fontMetrics().elidedText(m_message, Qt::ElideRight,
                                        int(textRect.width())));
    p.restore();
    return;
  }

  if (m_mode == Mode::Recording) {
    // Pulsing record dot.
    QColor red(218, 68, 83);
    red.setAlphaF(0.65 + 0.35 * std::sin(t * 4.0));
    p.setPen(Qt::NoPen);
    p.setBrush(red);
    p.drawEllipse(badge, 5, 5);

    // Elapsed time, in tabular figures so it does not wobble.
    QFont labelFont = font();
    labelFont.setFeature(QFont::Tag("tnum"), 1);
    QColor label = text;
    label.setAlphaF(0.7);
    const qint64 secs = m_recording.elapsed() / 1000;
    p.setFont(labelFont);
    p.setPen(label);
    p.drawText(QRectF(pill.right() - 54, pill.top(), 40, pill.height()),
               Qt::AlignVCenter | Qt::AlignRight,
               QStringLiteral("%1:%2").arg(secs / 60).arg(secs % 60, 2, 10,
                                                          QLatin1Char('0')));
  } else {
    // Spinner.
    p.setPen(QPen(accent, 2, Qt::SolidLine, Qt::RoundCap));
    p.setBrush(Qt::NoBrush);
    const QRectF arc(badge.x() - 6, badge.y() - 6, 12, 12);
    p.drawArc(arc, int(-t * 360 * 16) % (360 * 16), 270 * 16);
  }

  const bool withLabel = m_mode == Mode::Recording;
  paintWave(p,
            QRectF(pill.left() + 40, pill.top() + 8,
                   pill.width() - (withLabel ? 100 : 56), pill.height() - 16));
  p.restore();

  if (m_vsync && (m_mode == Mode::Recording || m_mode == Mode::Busy))
    QMetaObject::invokeMethod(this, &Overlay::requestNextFrame,
                              Qt::QueuedConnection);
}

void Overlay::paintWave(QPainter &p, const QRectF &area) {
  constexpr qreal barWidth = 3.0;
  constexpr qreal spacing = 5.0;
  const qreal t = m_clock.elapsed() / 1000.0;
  const qreal phase =
      m_mode == Mode::Recording
          ? std::clamp((m_clock.elapsed() - m_lastBar) / qreal(BarPeriodMs),
                       0.0, 1.0)
          : 0.0;
  const qreal eased = phase * phase * (3.0 - 2.0 * phase);
  const qreal scroll = phase * spacing;
  const int visible = std::min(BarCount, int(area.width() / spacing) + 1);

  const QColor background = palette().color(QPalette::Window);
  const QColor accent = palette().color(QPalette::Highlight);
  const QColor text = palette().color(QPalette::WindowText);
  constexpr qreal minAlpha = 0.85;

  // Keep the accent's hue but move it towards the foreground until even the
  // faintest bar has enough contrast against the pill. On light themes, the
  // pure accent often already does.
  QColor wave = accent;
  for (int i = 0; i <= 20; ++i) {
    wave = mixColor(accent, text, i / 20.0);
    if (contrastRatio(mixColor(background, wave, minAlpha), background) >= 4.0)
      break;
  }

  QColor color = wave;
  p.setPen(Qt::NoPen);

  for (int i = 0; i < visible; ++i) {
    const qreal x = area.right() - barWidth - i * spacing - scroll;
    if (x < area.left())
      break;

    qreal level = m_bars[i];
    if (i == 0 && m_mode == Mode::Recording) {
      level = std::max<qreal>(level, m_pending);
      // Grow or shrink the incoming bar over its first period instead of
      // popping it in.
      if (visible > 1)
        level = m_bars[1] + (level - m_bars[1]) * eased;
    }
    if (m_mode == Mode::Busy) {
      const qreal wave = 0.5 + 0.5 * std::sin(t * 5.0 - i * 0.42);
      level = std::max(level, 0.08 + 0.32 * wave * wave);
    }
    const qreal h = std::max(barWidth, std::pow(level, 0.85) * area.height());

    // Fade the oldest bars out towards the left edge, but keep them readable.
    const qreal edge =
        std::clamp((x - area.left()) / (area.width() * 0.3), 0.0, 1.0);
    color.setAlphaF(minAlpha + (1.0 - minAlpha) * edge);
    p.setBrush(color);
    p.drawRoundedRect(QRectF(x, area.center().y() - h / 2, barWidth, h),
                      barWidth / 2, barWidth / 2);
  }
}

void Overlay::mousePressEvent(QMouseEvent *event) {
  m_pressed = true;
  m_dragged = false;
  m_pressPos = event->position().toPoint();
}

void Overlay::mouseMoveEvent(QMouseEvent *event) {
  if (!m_pressed || !(event->buttons() & Qt::LeftButton))
    return;
  const QPoint delta = event->position().toPoint() - m_pressPos;
  if (!m_dragged && delta.manhattanLength() < 5)
    return;
  if (!m_canPosition) {
    // Plain Wayland toplevel: let the compositor move it (not persisted).
    if (!m_dragged && windowHandle())
      windowHandle()->startSystemMove();
    m_dragged = true;
    return;
  }
  const QSize screen = targetScreen()->geometry().size();
  const QSize own = pillWindowSize();
  if (m_layer) {
    if (!m_grabbing) {
      m_dragged = true;
      beginGrab();
      return;
    }
    // Wait until the compositor has resized the surface; until then the pointer
    // is still reported in the old, small surface and would throw the pill into
    // the corner.
    if (m_grabClock.elapsed() < 120)
      return;
    const QPoint cursor = event->position().toPoint();
    place({std::clamp(cursor.x() - m_pressPos.x(), 0,
                      screen.width() - own.width()),
           std::clamp(cursor.y() - m_pressPos.y(), 0,
                      screen.height() - own.height())});
    return;
  }
  m_dragged = true;
  // Plain X11 window: the move is applied at once, so local coordinates snap
  // back towards m_pressPos.
  place({std::clamp(m_topLeft.x() + delta.x(), 0, screen.width() - own.width()),
         std::clamp(m_topLeft.y() + delta.y(), 0,
                    screen.height() - own.height())});
}

void Overlay::mouseReleaseEvent(QMouseEvent *event) {
  if (!m_pressed)
    return;
  m_pressed = false;
  if (m_dragged) {
    endGrab();
    if (m_canPosition) {
      const QSize screen = targetScreen()->geometry().size();
      const QSize own = pillWindowSize();
      Config::setOverlayPosition(
          {(m_topLeft.x() + own.width() / 2.0) / screen.width(),
           (m_topLeft.y() + own.height() / 2.0) / screen.height()});
    }
    return;
  }
  if (event->button() == Qt::RightButton)
    Q_EMIT cancelRequested();
  else if (event->button() == Qt::LeftButton)
    Q_EMIT clicked();
}
