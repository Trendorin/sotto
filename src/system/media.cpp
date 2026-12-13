#include "system/media.h"
#include "core/log.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusReply>
#include <QElapsedTimer>
#include <QVariantMap>

#include <functional>

namespace {

const QString MprisPrefix = QStringLiteral("org.mpris.MediaPlayer2.");
const QString Playerctld = QStringLiteral("org.mpris.MediaPlayer2.playerctld");
const QString MprisPath = QStringLiteral("/org/mpris/MediaPlayer2");
const QString PlayerIface = QStringLiteral("org.mpris.MediaPlayer2.Player");
const QString PropertiesIface =
    QStringLiteral("org.freedesktop.DBus.Properties");

constexpr int CallTimeout = 250;
constexpr int ShutdownTimeout = 100;
constexpr int ShutdownBudget = 500;
constexpr int MaxPlayers = 64;
constexpr qint64 PositionConfirmedToleranceUs = 1'000'000;   // 1 s
constexpr qint64 PositionUnconfirmedToleranceUs = 2'000'000; // 2 s
constexpr qint64 PositionRewindUs = 200'000;                 // 200 ms

QVariantMap mapOf(const QVariant &value) {
  if (value.canConvert<QDBusArgument>()) {
    QVariantMap map;
    value.value<QDBusArgument>() >> map;
    return map;
  }
  return value.toMap();
}

QString trackIdOf(const QVariant &metadata) {
  const QVariantMap map = mapOf(metadata);
  const QVariant id = map.value(QStringLiteral("mpris:trackid"));
  if (id.canConvert<QDBusObjectPath>())
    return id.value<QDBusObjectPath>().path();
  return id.toString();
}

qint64 positionOf(const QVariant &value) {
  bool ok = false;
  const qint64 position = value.toLongLong(&ok);
  return ok ? position : -1;
}

QString statusOf(const QVariantMap &properties) {
  return properties.value(QStringLiteral("PlaybackStatus")).toString();
}

bool canOf(const QVariantMap &properties, const char *key) {
  const auto it = properties.constFind(QString::fromLatin1(key));
  return it == properties.constEnd() || it.value().toBool();
}

} // namespace

// One MPRIS player we have paused. It is a QObject only so the
// PropertiesChanged signal can be connected to its slot; when it is destroyed
// the subscription goes with it.
class MprisPlayer : public QObject {
  Q_OBJECT
public:
  MprisPlayer(MediaPause *media, const QString &service, const QString &owner,
              quint64 generation)
      : QObject(media), m_media(media), m_service(service), m_owner(owner),
        m_generation(generation) {}

  ~MprisPlayer() override {
    if (!m_owner.isEmpty())
      QDBusConnection::sessionBus().disconnect(
          m_owner, MprisPath, PropertiesIface,
          QStringLiteral("PropertiesChanged"), this,
          SLOT(onPropertiesChanged(QString, QVariantMap, QStringList)));
  }

  void begin();
  void resumeOrSkip();
  void resumeNow();

public Q_SLOTS:
  void onPropertiesChanged(const QString &interface, const QVariantMap &changed,
                           const QStringList &invalidated);

private:
  void
  properties(const std::function<void(bool, const QVariantMap &)> &callback);
  void send(const QString &method);
  void finish();
  bool stillOurs() const { return m_generation == m_media->m_generation; }

  MediaPause *m_media;
  QString m_service;
  QString m_owner;
  quint64 m_generation;
  QString m_trackId;
  qint64 m_position = -1;
  bool m_pausedByUs = false;
  bool m_sawPauseBeforeUs = false;
  bool m_confirmedPaused = false;
  bool m_userTookOver = false;
};

void MprisPlayer::begin() {
  // Watch before asking for the status: a pause that lands between the two
  // calls must not be mistaken for ours later.
  if (!QDBusConnection::sessionBus().connect(
          m_owner, MprisPath, PropertiesIface,
          QStringLiteral("PropertiesChanged"), this,
          SLOT(onPropertiesChanged(QString, QVariantMap, QStringList))))
    qCInfo(lcSotto) << "media: cannot watch" << m_service;

  properties([this](bool ok, const QVariantMap &props) {
    if (!stillOurs())
      return;
    if (!ok) {
      qCInfo(lcSotto) << "media: no answer from" << m_service;
      finish();
      return;
    }
    if (m_media->m_resumeRequested ||
        statusOf(props) != QLatin1String("Playing") ||
        !canOf(props, "CanPause") || m_sawPauseBeforeUs) {
      // A stop that arrived before this answer must not pause the player after
      // all.
      finish();
      return;
    }

    m_trackId = trackIdOf(props.value(QStringLiteral("Metadata")));
    m_position = positionOf(props.value(QStringLiteral("Position")));
    m_pausedByUs = true;
    send(QStringLiteral("Pause"));
    qCInfo(lcSotto) << "media paused" << m_service;
  });
}

void MprisPlayer::resumeOrSkip() {
  if (m_userTookOver) {
    finish();
    return;
  }

  properties([this](bool ok, const QVariantMap &props) {
    if (!ok) {
      // A player that does not answer might be gone or broken. Leave it paused
      // rather than risk starting playback the user paused themselves.
      qCInfo(lcSotto) << "media: not resuming, no answer from" << m_service;
      finish();
      return;
    }
    if (m_userTookOver) {
      finish();
      return;
    }

    const QString status = statusOf(props);
    const QString trackId = trackIdOf(props.value(QStringLiteral("Metadata")));
    const qint64 position = positionOf(props.value(QStringLiteral("Position")));

    if (status == QLatin1String("Playing") && m_pausedByUs && !m_userTookOver) {
      // The Pause may still be on the wire. Play is queued after it (same
      // connection, same destination), so the player ends up playing either
      // way; if a Pause lands later, this Play undoes it.
      send(QStringLiteral("Play"));
      qCInfo(lcSotto) << "media resumed (pause was in flight)" << m_service;
      finish();
      return;
    }

    const bool trackOk =
        m_trackId.isEmpty() || trackId.isEmpty() || trackId == m_trackId;
    bool positionOk = true;
    if (m_position >= 0 && position >= 0) {
      const qint64 tolerance = m_confirmedPaused
                                   ? PositionConfirmedToleranceUs
                                   : PositionUnconfirmedToleranceUs;
      positionOk = position >= m_position - PositionRewindUs &&
                   position - m_position <= tolerance;
    }
    // Without a PropertiesChanged confirmation, insist on a state fingerprint:
    // a player that does not tell us about changes must at least still be on
    // the same track at the same place.
    const bool fingerprint = m_position >= 0 && position >= 0 &&
                             !m_trackId.isEmpty() && !trackId.isEmpty();
    if (status == QLatin1String("Paused") && canOf(props, "CanPlay") &&
        trackOk && positionOk && (m_confirmedPaused || fingerprint)) {
      send(QStringLiteral("Play"));
      qCInfo(lcSotto) << "media resumed" << m_service;
    } else {
      qCInfo(lcSotto) << "media left paused" << m_service << status;
    }
    finish();
  });
}

void MprisPlayer::resumeNow() {
  if (m_userTookOver)
    return;

  // Short blocking calls only here: the app is quitting (or a new dictation is
  // starting) and a hung player must not keep us. On any doubt the player stays
  // paused.
  QDBusMessage get = QDBusMessage::createMethodCall(
      m_owner, MprisPath, PropertiesIface, QStringLiteral("GetAll"));
  get.setArguments({PlayerIface});
  QDBusReply<QVariantMap> reply =
      QDBusConnection::sessionBus().call(get, QDBus::Block, ShutdownTimeout);
  if (!reply.isValid())
    return;
  const QVariantMap props = reply.value();
  const QString status = statusOf(props);
  if (status == QLatin1String("Playing") && m_pausedByUs) {
    // Same in-flight Pause as in resumeOrSkip(): make sure the player ends up
    // playing.
    send(QStringLiteral("Play"));
    return;
  }
  if (status != QLatin1String("Paused") || !canOf(props, "CanPlay"))
    return;

  const QString trackId = trackIdOf(props.value(QStringLiteral("Metadata")));
  const qint64 position = positionOf(props.value(QStringLiteral("Position")));
  const bool trackOk =
      m_trackId.isEmpty() || trackId.isEmpty() || trackId == m_trackId;
  bool positionOk = true;
  if (m_position >= 0 && position >= 0) {
    const qint64 tolerance = m_confirmedPaused ? PositionConfirmedToleranceUs
                                               : PositionUnconfirmedToleranceUs;
    positionOk = position >= m_position - PositionRewindUs &&
                 position - m_position <= tolerance;
  }
  const bool fingerprint = m_position >= 0 && position >= 0 &&
                           !m_trackId.isEmpty() && !trackId.isEmpty();
  if (trackOk && positionOk && (m_confirmedPaused || fingerprint))
    send(QStringLiteral("Play"));
}

void MprisPlayer::onPropertiesChanged(const QString &interface,
                                      const QVariantMap &changed,
                                      const QStringList &) {
  if (interface != PlayerIface)
    return;
  const QString status =
      changed.value(QStringLiteral("PlaybackStatus")).toString();
  if (status.isEmpty())
    return;

  if (status == QLatin1String("Playing") ||
      status == QLatin1String("Stopped")) {
    if (m_pausedByUs && !m_userTookOver) {
      m_userTookOver = true;
      qCInfo(lcSotto) << "media: user took over" << m_service;
    }
  } else if (status == QLatin1String("Paused") && !m_pausedByUs) {
    // Someone paused it before we did: do not claim this pause.
    m_sawPauseBeforeUs = true;
  } else if (status == QLatin1String("Paused") && m_pausedByUs &&
             !m_userTookOver) {
    const bool first = !m_confirmedPaused;
    m_confirmedPaused = true;
    if (first) {
      // Refresh the fingerprint now that the player has really stopped: the
      // position from before Pause may have moved on a little while the player
      // was shutting playback down.
      properties([this](bool ok, const QVariantMap &props) {
        if (!ok || statusOf(props) != QLatin1String("Paused"))
          return;
        m_trackId = trackIdOf(props.value(QStringLiteral("Metadata")));
        m_position = positionOf(props.value(QStringLiteral("Position")));
      });
    }
  }
}

void MprisPlayer::properties(
    const std::function<void(bool, const QVariantMap &)> &callback) {
  QDBusMessage msg = QDBusMessage::createMethodCall(
      m_owner, MprisPath, PropertiesIface, QStringLiteral("GetAll"));
  msg.setArguments({PlayerIface});
  auto *watcher = new QDBusPendingCallWatcher(
      QDBusConnection::sessionBus().asyncCall(msg, CallTimeout), this);
  QObject::connect(watcher, &QDBusPendingCallWatcher::finished, this,
                   [callback](QDBusPendingCallWatcher *w) {
                     w->deleteLater();
                     if (w->isError()) {
                       callback(false, {});
                       return;
                     }
                     QDBusPendingReply<QVariantMap> reply = *w;
                     if (reply.isError()) {
                       callback(false, {});
                       return;
                     }
                     callback(true, reply.value());
                   });
}

void MprisPlayer::send(const QString &method) {
  QDBusMessage msg =
      QDBusMessage::createMethodCall(m_owner, MprisPath, PlayerIface, method);
  if (!QDBusConnection::sessionBus().send(msg))
    qCInfo(lcSotto) << "media:" << method << "failed for" << m_service;
}

void MprisPlayer::finish() {
  m_media->drop(this);
  deleteLater();
}

MediaPause::MediaPause(QObject *parent) : QObject(parent) {}

MediaPause::~MediaPause() { resumeNow(); }

void MediaPause::add(MprisPlayer *player) {
  if (!m_players.contains(player))
    m_players.append(player);
}

void MediaPause::drop(MprisPlayer *player) {
  m_players.removeAll(player);
  if (m_players.isEmpty())
    m_resumeRequested = false;
}

void MediaPause::pausePlaying() {
  if (!m_players.isEmpty())
    resumeNow();
  ++m_generation;

  const auto names =
      QDBusConnection::sessionBus().interface()->registeredServiceNames();
  if (!names.isValid())
    return;
  int count = 0;
  for (const QString &service : names.value()) {
    if (count >= MaxPlayers)
      break;
    if (!service.startsWith(MprisPrefix) ||
        service.size() == MprisPrefix.size() || service == Playerctld)
      continue;
    const QString owner = QDBusConnection::sessionBus()
                              .interface()
                              ->serviceOwner(service)
                              .value();
    if (owner.isEmpty())
      continue;
    ++count;
    auto *player = new MprisPlayer(this, service, owner, m_generation);
    add(player);
    player->begin();
  }
}

void MediaPause::resumePaused() {
  if (m_players.isEmpty() || m_resumeRequested)
    return;
  m_resumeRequested = true;
  const auto players = m_players;
  for (MprisPlayer *player : players)
    player->resumeOrSkip();
}

void MediaPause::resumeNow() {
  m_resumeRequested = false;
  const auto players = m_players;
  m_players.clear();
  QElapsedTimer budget;
  budget.start();
  for (MprisPlayer *player : players) {
    if (budget.elapsed() > ShutdownBudget)
      break;
    player->resumeNow();
    delete player;
  }
}

#include "media.moc"
