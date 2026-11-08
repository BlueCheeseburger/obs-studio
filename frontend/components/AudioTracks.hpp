#pragma once

#include <obs.hpp>

#include <QColor>
#include <QFrame>
#include <QObject>
#include <QString>

#include <vector>

class QHBoxLayout;
class QLabel;
class QMenu;
class QPushButton;

/* Audio track routing model used by the Audio Mixer.
 *
 * Audio reaches an output only through mixer tracks: the stream sends one
 * track (AdvOut/TrackIndex) and recordings store a set of tracks
 * (AdvOut/RecTracks). A source's "output visibility" for audio is therefore
 * just which of those tracks it is on. These helpers read and change that
 * layout in the active profile. */
namespace AudioTracks {

struct Column {
	int track; /* 1-based */
	QString name;
	bool recorded;
	bool stream;
};

bool IsAdvanced();
int StreamTrack();
uint32_t RecordedMask();
uint32_t StreamMask();
QString CustomName(int track);
QString TrackName(int track);
QString Describe(int track);

/* Tracks shown in the mixer: every recorded track plus the stream track. */
std::vector<Column> Columns();

/* True while an output that consumes the track layout is running, in which
 * case the layout (not source membership) is locked. */
bool LayoutLocked();

void SetTrackName(int track, const QString &name);
bool SetRecorded(int track, bool recorded);
bool SetStreamTrack(int track);
/* Moves the stream onto an unused track holding a copy of the current stream
 * track's sources, so stream and recording can differ. Returns the new track,
 * or 0 if no track is free. */
int GiveStreamOwnMix();
/* Records the lowest unused track. Returns it, or 0 if all are in use. */
int AddTrack();

/* "Stream + Rec", "Stream", "Rec" or "" (nowhere) for a track mask. */
QString OutputSummary(uint32_t mixers);
QString OutputTooltip(uint32_t mixers);

/* Fills a menu with one submenu per track (rename, recorded, stream) plus
 * "Add a track". */
void PopulateLayoutMenu(QMenu *menu, QWidget *parent);

} // namespace AudioTracks

/* Broadcasts track layout changes (names, recorded set, stream track). */
class AudioTracksNotifier : public QObject {
	Q_OBJECT

public:
	static AudioTracksNotifier *Get();
	void notify() { emit changed(); }

signals:
	void changed();
};

/* Row of numbered toggles showing which tracks a source is on. */
class AudioTrackStrip : public QFrame {
	Q_OBJECT

	OBSWeakSource weakSource;
	QHBoxLayout *layout;
	std::vector<QPushButton *> buttons;

public:
	explicit AudioTrackStrip(obs_source_t *source, QWidget *parent = nullptr);

public slots:
	void rebuild();
	void refresh();
};
