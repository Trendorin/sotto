#pragma once

#include <QList>
#include <QObject>

class MprisPlayer;

class MediaPause : public QObject {
  Q_OBJECT
public:
  explicit MediaPause(QObject *parent = nullptr);
  ~MediaPause() override;

  void pausePlaying();
  // Asks each player in the background whether it is still ours, then resumes
  // it. Called when the recording stops.
  void resumePaused();
  // Best effort, for shutdown or before a new dictation: short blocking calls,
  // never hangs.
  void resumeNow();

private:
  friend class MprisPlayer;
  void add(MprisPlayer *player);
  void drop(MprisPlayer *player);

  QList<MprisPlayer *> m_players;
  quint64 m_generation = 0;
  bool m_resumeRequested = false;
};
