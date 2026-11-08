#include "AudioTracks.hpp"

#include <dialogs/NameDialog.hpp>
#include <widgets/OBSBasic.hpp>

#include <util/config-file.h>

#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QPointer>

#include <Idian/Utils.hpp>

#include <functional>

#include "moc_AudioTracks.cpp"

namespace {

constexpr uint32_t ALL_TRACKS = (1u << MAX_AUDIO_MIXES) - 1;

config_t *ProfileConfig()
{
	OBSBasic *main = OBSBasic::Get();
	return main ? main->Config() : nullptr;
}

uint32_t Bit(int track)
{
	return 1u << (track - 1);
}

/* Saves the profile and rebuilds the outputs so the new layout is used by the
 * next stream/recording. */
void ApplyLayoutChange()
{
	config_t *config = ProfileConfig();
	if (!config)
		return;
	config_save_safe(config, "tmp", nullptr);

	OBSBasic *main = OBSBasic::Get();
	if (!main->Active())
		main->ResetOutputs();
	AudioTracksNotifier::Get()->notify();
}

void ForEachAudioSource(std::function<void(obs_source_t *)> fn)
{
	obs_enum_sources(
		[](void *param, obs_source_t *source) {
			if ((obs_source_get_output_flags(source) & OBS_SOURCE_AUDIO) != 0)
				(*static_cast<std::function<void(obs_source_t *)> *>(param))(source);
			return true;
		},
		&fn);
}

const char *TrackNameKey(int track)
{
	static const char *keys[MAX_AUDIO_MIXES] = {"Track1Name", "Track2Name", "Track3Name",
						    "Track4Name", "Track5Name", "Track6Name"};
	return keys[track - 1];
}

} // namespace

namespace AudioTracks {

bool IsAdvanced()
{
	config_t *config = ProfileConfig();
	if (!config)
		return false;
	const char *mode = config_get_string(config, "Output", "Mode");
	return mode && astrcmpi(mode, "Advanced") == 0;
}

int StreamTrack()
{
	config_t *config = ProfileConfig();
	int track = config ? (int)config_get_int(config, "AdvOut", "TrackIndex") : 1;
	return (track < 1 || track > MAX_AUDIO_MIXES) ? 1 : track;
}

uint32_t StreamMask()
{
	return IsAdvanced() ? Bit(StreamTrack()) : 1u;
}

uint32_t RecordedMask()
{
	if (!IsAdvanced())
		return 1u;
	config_t *config = ProfileConfig();
	uint32_t mask = config ? (uint32_t)config_get_int(config, "AdvOut", "RecTracks") & ALL_TRACKS : 0;
	/* AdvancedOutput falls back to the stream track when none is set */
	return mask ? mask : StreamMask();
}

QString CustomName(int track)
{
	config_t *config = ProfileConfig();
	const char *name = config ? config_get_string(config, "AdvOut", TrackNameKey(track)) : nullptr;
	return QString::fromUtf8(name ? name : "").trimmed();
}

QString TrackName(int track)
{
	QString name = CustomName(track);
	return name.isEmpty() ? QString("Track %1").arg(track) : name;
}

QString Describe(int track)
{
	QString name = CustomName(track);
	return name.isEmpty() ? QString("Track %1").arg(track) : QString("Track %1 · %2").arg(track).arg(name);
}

std::vector<Column> Columns()
{
	std::vector<Column> cols;
	if (!IsAdvanced()) {
		cols.push_back({1, "Track 1", true, true});
		return cols;
	}

	uint32_t rec = RecordedMask();
	int stream = StreamTrack();
	for (int t = 1; t <= MAX_AUDIO_MIXES; t++) {
		bool recorded = (rec & Bit(t)) != 0;
		if (recorded || t == stream)
			cols.push_back({t, TrackName(t), recorded, t == stream});
	}
	return cols;
}

bool LayoutLocked()
{
	OBSBasic *main = OBSBasic::Get();
	return main && main->Active();
}

void SetTrackName(int track, const QString &name)
{
	config_t *config = ProfileConfig();
	if (!config)
		return;
	config_set_string(config, "AdvOut", TrackNameKey(track), name.trimmed().toUtf8().constData());
	ApplyLayoutChange();
}

bool SetRecorded(int track, bool recorded)
{
	config_t *config = ProfileConfig();
	if (!config || !IsAdvanced() || LayoutLocked())
		return false;

	uint32_t mask = RecordedMask();
	mask = recorded ? (mask | Bit(track)) : (mask & ~Bit(track));
	if (mask == 0)
		return false;

	config_set_int(config, "AdvOut", "RecTracks", mask);
	ApplyLayoutChange();
	return true;
}

bool SetStreamTrack(int track)
{
	config_t *config = ProfileConfig();
	if (!config || !IsAdvanced() || LayoutLocked())
		return false;

	config_set_int(config, "AdvOut", "TrackIndex", track);
	ApplyLayoutChange();
	return true;
}

int GiveStreamOwnMix()
{
	config_t *config = ProfileConfig();
	if (!config || !IsAdvanced() || LayoutLocked())
		return 0;

	int oldStream = StreamTrack();
	uint32_t used = RecordedMask() | Bit(oldStream);
	int vod = (int)config_get_int(config, "AdvOut", "VodTrackIndex");

	/* use the highest free track so low numbers stay with the recording */
	int target = 0;
	for (int t = MAX_AUDIO_MIXES; t >= 1; t--) {
		if ((used & Bit(t)) == 0 && t != vod) {
			target = t;
			break;
		}
	}
	if (!target)
		return 0;

	uint32_t from = Bit(oldStream), to = Bit(target);
	ForEachAudioSource([&](obs_source_t *source) {
		uint32_t mixers = obs_source_get_audio_mixers(source);
		uint32_t want = (mixers & from) ? (mixers | to) : (mixers & ~to);
		if (want != mixers)
			obs_source_set_audio_mixers(source, want);
	});

	if (CustomName(target).isEmpty())
		config_set_string(config, "AdvOut", TrackNameKey(target), "Stream");
	config_set_int(config, "AdvOut", "TrackIndex", target);
	ApplyLayoutChange();
	OBSBasic::Get()->SaveProject();
	return target;
}

int AddTrack()
{
	config_t *config = ProfileConfig();
	if (!config || !IsAdvanced() || LayoutLocked())
		return 0;

	uint32_t used = RecordedMask() | Bit(StreamTrack());
	for (int t = 1; t <= MAX_AUDIO_MIXES; t++) {
		if ((used & Bit(t)) == 0) {
			config_set_int(config, "AdvOut", "RecTracks", RecordedMask() | Bit(t));
			ApplyLayoutChange();
			return t;
		}
	}
	return 0;
}

QString OutputSummary(uint32_t mixers)
{
	bool stream = (mixers & StreamMask()) != 0;
	bool rec = (mixers & RecordedMask()) != 0;
	if (stream && rec)
		return "Stream + Rec";
	if (stream)
		return "Stream only";
	if (rec)
		return "Rec only";
	return "";
}

QString OutputTooltip(uint32_t mixers)
{
	QStringList lines;
	if (mixers & StreamMask())
		lines << QString("Heard on stream (%1)").arg(Describe(StreamTrack()));
	else
		lines << "Not heard on stream";

	QStringList recTracks;
	for (int t = 1; t <= MAX_AUDIO_MIXES; t++) {
		if ((RecordedMask() & Bit(t)) && (mixers & Bit(t)))
			recTracks << Describe(t);
	}
	if (recTracks.isEmpty())
		lines << "Not in recordings";
	else
		lines << "In recordings on: " + recTracks.join(", ");
	return lines.join("\n");
}

} // namespace AudioTracks

AudioTracksNotifier *AudioTracksNotifier::Get()
{
	static AudioTracksNotifier *notifier = new AudioTracksNotifier;
	return notifier;
}

/* ------------------------------------------------------------------------- */

AudioTrackStrip::AudioTrackStrip(obs_source_t *source, QWidget *parent)
	: QFrame(parent),
	  weakSource(OBSGetWeakRef(source))
{
	setObjectName("audioTrackStrip");
	layout = new QHBoxLayout(this);
	layout->setContentsMargins(4, 0, 4, 0);
	layout->setSpacing(3);
	setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Maximum);

	connect(AudioTracksNotifier::Get(), &AudioTracksNotifier::changed, this, &AudioTrackStrip::rebuild);
	rebuild();
}

void AudioTrackStrip::rebuild()
{
	for (QPushButton *b : buttons)
		b->deleteLater();
	buttons.clear();

	bool advanced = AudioTracks::IsAdvanced();
	setVisible(advanced);
	if (!advanced)
		return;

	for (const AudioTracks::Column &col : AudioTracks::Columns()) {
		QPushButton *b = new QPushButton(this);
		b->setCheckable(true);
		b->setFocusPolicy(Qt::TabFocus);
		b->setText(col.recorded ? QString::number(col.track) : QString("Live"));
		idian::Utils::addClass(b, "btn-track");
		b->setProperty("track", col.track);

		int track = col.track;
		connect(b, &QPushButton::clicked, this, [this, track](bool checked) {
			OBSSource source = OBSGetStrongRef(weakSource);
			if (!source)
				return;
			uint32_t mixers = obs_source_get_audio_mixers(source);
			uint32_t bit = 1u << (track - 1);
			obs_source_set_audio_mixers(source, checked ? (mixers | bit) : (mixers & ~bit));
			OBSBasic::Get()->SaveProject();
		});

		layout->addWidget(b);
		buttons.push_back(b);
	}
	refresh();
}

void AudioTrackStrip::refresh()
{
	OBSSource source = OBSGetStrongRef(weakSource);
	if (!source)
		return;

	uint32_t mixers = obs_source_get_audio_mixers(source);
	QString name = QString::fromUtf8(obs_source_get_name(source));
	int stream = AudioTracks::StreamTrack();

	for (QPushButton *b : buttons) {
		int track = b->property("track").toInt();
		bool on = (mixers & (1u << (track - 1))) != 0;
		QSignalBlocker block(b);
		b->setChecked(on);

		QStringList where;
		if (AudioTracks::RecordedMask() & (1u << (track - 1)))
			where << "saved in recordings";
		if (track == stream)
			where << "sent to the stream";
		b->setToolTip(QString("%1 (%2)\n%3 is %4 this track. Click to %5.")
				      .arg(AudioTracks::Describe(track), where.join(", "), name,
					   on ? "on" : "not on", on ? "remove it" : "add it"));
	}
}

/* ------------------------------------------------------------------------- */

static void AddTrackActions(QMenu *menu, QWidget *parent, int track)
{
	bool locked = AudioTracks::LayoutLocked();
	uint32_t bit = 1u << (track - 1);
	bool recorded = (AudioTracks::RecordedMask() & bit) != 0;
	bool stream = AudioTracks::StreamTrack() == track;

	QPointer<QWidget> owner = parent;
	menu->addAction("Rename…", parent, [owner, track]() {
		std::string name = AudioTracks::CustomName(track).toStdString();
		if (NameDialog::AskForName(owner, "Rename track", QString("Name for track %1:").arg(track), name,
					   QString("Track %1").arg(track), 40))
			AudioTracks::SetTrackName(track, QString::fromStdString(name));
	});

	QAction *recAction = menu->addAction("Save in recordings");
	recAction->setCheckable(true);
	recAction->setChecked(recorded);
	recAction->setEnabled(!locked);
	QObject::connect(recAction, &QAction::triggered, parent, [owner, track](bool checked) {
		if (!AudioTracks::SetRecorded(track, checked))
			QMessageBox::information(owner, "Track not removed", "Recordings need at least one audio track.");
	});

	QAction *streamAction = menu->addAction("Send to stream");
	streamAction->setCheckable(true);
	streamAction->setChecked(stream);
	streamAction->setEnabled(!locked && !stream);
	QObject::connect(streamAction, &QAction::triggered, parent, [track]() { AudioTracks::SetStreamTrack(track); });

	if (stream && recorded) {
		QAction *own = menu->addAction("Give the stream its own mix");
		own->setEnabled(!locked);
		QObject::connect(own, &QAction::triggered, parent, [owner]() {
			if (!AudioTracks::GiveStreamOwnMix())
				QMessageBox::information(owner, "No free track",
							 "All audio tracks are in use. Remove one from recordings first.");
		});
	}
}

void AudioTracks::PopulateLayoutMenu(QMenu *menu, QWidget *parent)
{
	bool locked = LayoutLocked();
	for (const Column &col : Columns()) {
		QStringList where;
		if (col.recorded)
			where << "Rec";
		if (col.stream)
			where << "Live";
		QMenu *sub = menu->addMenu(QString("%1   (%2)").arg(Describe(col.track), where.join(" · ")));
		AddTrackActions(sub, parent, col.track);
	}

	menu->addSeparator();
	QAction *add = menu->addAction("Add a track");
	add->setEnabled(!locked);
	QPointer<QWidget> owner = parent;
	QObject::connect(add, &QAction::triggered, parent, [owner]() {
		if (!AudioTracks::AddTrack())
			QMessageBox::information(owner, "No free track", "All 6 audio tracks are already in use.");
	});

	if (locked) {
		QAction *note = menu->addAction("Stop streaming, recording and replay buffer to change tracks");
		note->setEnabled(false);
	}
}
