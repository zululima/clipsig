#include <QApplication>
#include <QAudioOutput>
#include <QCheckBox>
#include <QClipboard>
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QMediaPlayer>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QShortcut>
#include <QSplitter>
#include <QStandardPaths>
#include <QTextStream>
#include <QTimer>
#include <QVBoxLayout>
#include <QVideoWidget>
#include <algorithm>
#include <functional>

namespace {

// Signal Desktop 8.37 re-encodes every video it sends (handleVideoAttachment and the
// videoTranscodingConfiguration defaults in its bundle). For numbers outside its short
// country list, Finland's included: High is 720 px on the shorter side at up to 4 Mbps for
// clips up to 6:00, Standard 480 px at 1 Mbps up to 15:00, and it refuses longer clips.
// It keeps only the first audio track. Its server can change these numbers.
constexpr int kShortSide = 720;
constexpr qint64 kHighMaxMs = 6 * 60 * 1000;
constexpr qint64 kMaxMs = 15 * 60 * 1000;
constexpr qint64 kMinClipMs = 500;

const QLocale kEnglish(QLocale::English);

QString fmtTime(qint64 ms, bool tenths = false) {
    ms = std::max<qint64>(0, ms);
    const qint64 s = ms / 1000;
    QString t = s >= 3600
        ? QString("%1:%2:%3").arg(s / 3600).arg(s / 60 % 60, 2, 10, QChar('0')).arg(s % 60, 2, 10, QChar('0'))
        : QString("%1:%2").arg(s / 60).arg(s % 60, 2, 10, QChar('0'));
    if (tenths) t += QString(".%1").arg(ms % 1000 / 100);
    return t;
}

QString fileTag(qint64 ms) {
    const qint64 s = ms / 1000;
    if (s >= 3600)
        return QString("%1h%2m%3s").arg(s / 3600).arg(s / 60 % 60, 2, 10, QChar('0')).arg(s % 60, 2, 10, QChar('0'));
    return QString("%1m%2s").arg(s / 60).arg(s % 60, 2, 10, QChar('0'));
}

QString sizeText(qint64 bytes) {
    return kEnglish.formattedDataSize(bytes, 1, QLocale::DataSizeTraditionalFormat);
}

QString whenText(const QDateTime &t) {
    const QDate d = t.date(), today = QDate::currentDate();
    const QString day = d == today ? "Today"
        : d == today.addDays(-1) ? "Yesterday"
        : kEnglish.toString(d, "ddd d MMM");
    return day + " " + t.toString("HH:mm");
}

QString homeShort(const QString &path) {
    const QString home = QDir::homePath();
    return path.startsWith(home + "/") ? "~" + path.mid(home.size()) : path;
}

QStringList clipDirs() {
    QStringList dirs;
    QFile f(QDir::home().filePath(".config/gpu-screen-recorder/config_ui"));
    if (f.open(QIODevice::ReadOnly)) {
        const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
        for (const char *mode : {"replay", "record"}) {
            const QString d = o.value(mode).toObject().value("save_directory").toString();
            if (!d.isEmpty()) dirs << d;
        }
    }
    dirs << QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    dirs.removeDuplicates();
    return dirs;
}

struct Clip {
    QString path;
    QDateTime time;
    qint64 size = 0;
};

QList<Clip> findClips(int limit = 30) {
    QList<Clip> clips;
    for (const QString &d : clipDirs()) {
        const auto files = QDir(d).entryInfoList({"*.mkv", "*.mp4", "*.webm", "*.mov", "*.flv"}, QDir::Files);
        for (const QFileInfo &fi : files) clips.append({fi.absoluteFilePath(), fi.lastModified(), fi.size()});
    }
    std::sort(clips.begin(), clips.end(), [](const Clip &a, const Clip &b) { return a.time > b.time; });
    if (clips.size() > limit) clips.resize(limit);
    return clips;
}

struct Probe {
    qint64 durationMs = 0;
    int audioTracks = 0;
    int width = 0;
    int height = 0;
};

Probe parseProbe(const QByteArray &json) {
    const QJsonObject o = QJsonDocument::fromJson(json).object();
    Probe r;
    r.durationMs = qRound64(o["format"].toObject()["duration"].toString().toDouble() * 1000);
    for (const auto &s : o["streams"].toArray()) {
        const QJsonObject so = s.toObject();
        if (so["codec_type"] == "audio") {
            r.audioTracks++;
        } else if (so["codec_type"] == "video" && r.width == 0) {
            r.width = so["width"].toInt();
            r.height = so["height"].toInt();
        }
    }
    return r;
}

QStringList probeArgs(const QString &path) {
    return {"-v", "error", "-show_entries", "format=duration:stream=codec_type,width,height", "-of", "json", path};
}

Probe probe(const QString &path) {
    QProcess p;
    p.start("ffprobe", probeArgs(path));
    if (!p.waitForFinished(20000) || p.exitCode() != 0) return {};
    return parseProbe(p.readAllStandardOutput());
}

QMimeData *fileMime(const QString &path) {
    auto *m = new QMimeData;
    const QUrl url = QUrl::fromLocalFile(path);
    m->setUrls({url});
    m->setData("x-special/gnome-copied-files", "copy\n" + url.toEncoded());
    return m;
}

// The clip's timeline: a playhead, and start and end handles that are dragged to trim.
class Timeline : public QWidget {
public:
    std::function<void(qint64)> onSeek;
    std::function<void(qint64)> onStart;
    std::function<void(qint64)> onEnd;

    Timeline() {
        setMouseTracking(true);
        setMinimumHeight(54);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    }
    void setDuration(qint64 d) { duration_ = d; update(); }
    void setPosition(qint64 p) {
        if (drag_ == Drag::None) position_ = p;
        update();
    }
    void setRange(qint64 in, qint64 out) {
        in_ = in;
        out_ = out;
        update();
    }
    qreal handleX(bool start) const { return xOf(start ? in_ : out_); }

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QRectF track = trackRect();
        const QPalette pal = palette();
        p.setPen(Qt::NoPen);
        p.setBrush(pal.color(QPalette::Mid));
        p.drawRoundedRect(track, 4, 4);
        if (duration_ <= 0) return;

        const qreal xi = xOf(in_), xo = xOf(out_);
        QColor band = pal.color(QPalette::Highlight);
        band.setAlpha(110);
        p.setBrush(band);
        p.drawRect(QRectF(QPointF(xi, track.top() - 6), QPointF(xo, track.bottom() + 6)));

        drawHandle(p, xi, true);
        drawHandle(p, xo, false);

        const qreal xp = xOf(position_);
        p.setPen(QPen(pal.color(QPalette::WindowText), 2));
        p.drawLine(QPointF(xp, track.top() - 12), QPointF(xp, track.bottom() + 12));
        p.setPen(Qt::NoPen);
        p.setBrush(pal.color(QPalette::WindowText));
        QPainterPath tri;
        tri.moveTo(xp - 6, track.top() - 18);
        tri.lineTo(xp + 6, track.top() - 18);
        tri.lineTo(xp, track.top() - 10);
        tri.closeSubpath();
        p.drawPath(tri);
    }

    void mousePressEvent(QMouseEvent *e) override {
        if (e->button() != Qt::LeftButton || duration_ <= 0) return;
        const qreal x = e->position().x();
        drag_ = hit(x);
        moveTo(x);
    }
    void mouseMoveEvent(QMouseEvent *e) override {
        const qreal x = e->position().x();
        if (drag_ != Drag::None) {
            moveTo(x);
        } else {
            setCursor(hit(x) == Drag::Playhead ? Qt::ArrowCursor : Qt::SizeHorCursor);
        }
    }
    void mouseReleaseEvent(QMouseEvent *) override { drag_ = Drag::None; }

private:
    enum class Drag { None, Playhead, Start, End };

    QRectF trackRect() const { return QRectF(14, height() / 2.0 - 4, width() - 28, 8); }
    qreal xOf(qint64 ms) const {
        const QRectF t = trackRect();
        return t.left() + t.width() * (duration_ > 0 ? qreal(ms) / duration_ : 0);
    }
    qint64 msOf(qreal x) const {
        const QRectF t = trackRect();
        return std::clamp<qint64>(qRound64((x - t.left()) / t.width() * duration_), 0, duration_);
    }

    Drag hit(qreal x) const {
        const qreal di = std::abs(x - xOf(in_)), dout = std::abs(x - xOf(out_));
        if (std::min(di, dout) > 10) return Drag::Playhead;
        if (di == dout) return x < xOf(in_) ? Drag::Start : Drag::End;
        return di < dout ? Drag::Start : Drag::End;
    }

    void moveTo(qreal x) {
        const qint64 ms = msOf(x);
        switch (drag_) {
        case Drag::Playhead:
            position_ = ms;
            if (onSeek) onSeek(ms);
            break;
        case Drag::Start:
            if (onStart) onStart(std::min(ms, out_ - kMinClipMs));
            break;
        case Drag::End:
            if (onEnd) onEnd(std::max(ms, in_ + kMinClipMs));
            break;
        case Drag::None:
            break;
        }
        update();
    }

    void drawHandle(QPainter &p, qreal x, bool start) {
        const QRectF t = trackRect();
        const QColor c = palette().color(QPalette::Highlight).darker(drag_ == (start ? Drag::Start : Drag::End) ? 140 : 115);
        p.setPen(Qt::NoPen);
        p.setBrush(c);
        const qreal top = t.top() - 16, bottom = t.bottom() + 16, w = 6, lip = 8;
        QPainterPath b;
        if (start) {
            b.addRect(QRectF(x - w, top, w, bottom - top));
            b.addRect(QRectF(x - w, top, w + lip, 4));
            b.addRect(QRectF(x - w, bottom - 4, w + lip, 4));
        } else {
            b.addRect(QRectF(x, top, w, bottom - top));
            b.addRect(QRectF(x - lip, top, w + lip, 4));
            b.addRect(QRectF(x - lip, bottom - 4, w + lip, 4));
        }
        p.drawPath(b.simplified());
    }

    qint64 duration_ = 0, position_ = 0, in_ = 0, out_ = 0;
    Drag drag_ = Drag::None;
};

class MainWindow : public QWidget {
public:
    MainWindow() {
        setWindowTitle("Clip to Signal");
        resize(1320, 800);
        selftestDir_ = qEnvironmentVariable("CLIPSIG_SELFTEST");
        outDir_ = selftestDir_.isEmpty()
            ? QDir(QStandardPaths::writableLocation(QStandardPaths::DownloadLocation)).filePath("clipsig")
            : selftestDir_;
        cacheDir_ = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + "/thumbs";
        QDir().mkpath(cacheDir_);

        list_ = new QListWidget;
        list_->setIconSize(QSize(160, 90));
        list_->setSpacing(2);
        list_->setMinimumWidth(300);
        auto *refresh = new QPushButton(QIcon::fromTheme("view-refresh"), "Refresh");
        auto *left = new QWidget;
        auto *leftBox = new QVBoxLayout(left);
        leftBox->setContentsMargins(0, 0, 0, 0);
        leftBox->addWidget(new QLabel("<b>Latest clips</b>"));
        leftBox->addWidget(list_, 1);
        leftBox->addWidget(refresh);

        video_ = new QVideoWidget;
        video_->setMinimumSize(640, 360);
        video_->setStyleSheet("background: black;");
        audio_ = new QAudioOutput(this);
        player_ = new QMediaPlayer(this);
        player_->setAudioOutput(audio_);
        player_->setVideoOutput(video_);

        playBtn_ = new QPushButton(QIcon::fromTheme("media-playback-start"), "");
        playBtn_->setToolTip("Play or pause (Space)");
        timeline_ = new Timeline;
        timeLbl_ = new QLabel("0:00 / 0:00");
        auto *transport = new QHBoxLayout;
        transport->addWidget(playBtn_);
        transport->addWidget(timeline_, 1);
        transport->addWidget(timeLbl_);

        rangeLbl_ = new QLabel;
        wholeBtn_ = new QPushButton("Whole clip");
        auto *rangeRow = new QHBoxLayout;
        rangeRow->addWidget(rangeLbl_);
        rangeRow->addStretch(1);
        rangeRow->addWidget(wholeBtn_);

        infoLbl_ = new QLabel;
        infoLbl_->setWordWrap(true);

        nameEdit_ = new QLineEdit;
        nameEdit_->setClearButtonEnabled(true);
        auto *nameRow = new QHBoxLayout;
        nameRow->addWidget(new QLabel("Name"));
        nameRow->addWidget(nameEdit_, 1);
        nameRow->addWidget(new QLabel(".mp4"));

        micBox_ = new QCheckBox("Include my mic (the clip's second audio track)");
        micBox_->setChecked(true);
        makeBtn_ = new QPushButton(QIcon::fromTheme("document-send"), "Make for Signal");
        makeBtn_->setDefault(true);
        makeBtn_->setMinimumHeight(40);
        auto *makeRow = new QHBoxLayout;
        makeRow->addWidget(micBox_);
        makeRow->addStretch(1);
        makeRow->addWidget(makeBtn_);

        progress_ = new QProgressBar;
        progress_->setRange(0, 1000);
        progress_->hide();
        statusLbl_ = new QLabel;
        statusLbl_->setWordWrap(true);
        statusLbl_->setTextInteractionFlags(Qt::TextSelectableByMouse);

        auto *right = new QWidget;
        auto *rightBox = new QVBoxLayout(right);
        rightBox->setContentsMargins(0, 0, 0, 0);
        rightBox->addWidget(video_, 1);
        rightBox->addLayout(transport);
        rightBox->addLayout(rangeRow);
        rightBox->addWidget(infoLbl_);
        rightBox->addLayout(nameRow);
        rightBox->addLayout(makeRow);
        rightBox->addWidget(progress_);
        rightBox->addWidget(statusLbl_);

        auto *split = new QSplitter;
        split->addWidget(left);
        split->addWidget(right);
        split->setStretchFactor(1, 1);
        auto *box = new QVBoxLayout(this);
        box->addWidget(split);

        for (QPushButton *b : {playBtn_, wholeBtn_, refresh}) b->setFocusPolicy(Qt::NoFocus);

        scrubTimer_ = new QTimer(this);
        scrubTimer_->setSingleShot(true);
        scrubTimer_->setInterval(40);
        connect(scrubTimer_, &QTimer::timeout, this, [this] {
            if (scrubTo_ >= 0) player_->setPosition(std::exchange(scrubTo_, -1));
        });

        timeline_->onSeek = [this](qint64 ms) { scrub(ms, false); };
        timeline_->onStart = [this](qint64 ms) {
            in_ = ms;
            defaultTrim_ = false;
            updateInfo();
            scrub(ms, true);
        };
        timeline_->onEnd = [this](qint64 ms) {
            out_ = ms;
            defaultTrim_ = false;
            updateInfo();
            scrub(ms, true);
        };

        connect(list_, &QListWidget::currentRowChanged, this, [this](int row) { selectRow(row); });
        connect(refresh, &QPushButton::clicked, this, [this] { reload(); });
        connect(playBtn_, &QPushButton::clicked, this, [this] { togglePlay(); });
        connect(player_, &QMediaPlayer::positionChanged, this, [this](qint64 pos) {
            timeline_->setPosition(pos);
            timeLbl_->setText(fmtTime(pos) + " / " + fmtTime(probe_.durationMs));
        });
        connect(player_, &QMediaPlayer::playbackStateChanged, this, [this](QMediaPlayer::PlaybackState s) {
            playBtn_->setIcon(QIcon::fromTheme(s == QMediaPlayer::PlayingState ? "media-playback-pause" : "media-playback-start"));
        });
        connect(player_, &QMediaPlayer::mediaStatusChanged, this, [this](QMediaPlayer::MediaStatus s) {
            if (s == QMediaPlayer::LoadedMedia && pendingSeek_ >= 0) {
                const qint64 seek = std::exchange(pendingSeek_, -1);
                player_->pause();
                player_->setPosition(seek);
            }
        });
        connect(wholeBtn_, &QPushButton::clicked, this, [this] {
            in_ = 0;
            out_ = probe_.durationMs;
            defaultTrim_ = false;
            updateInfo();
        });
        connect(makeBtn_, &QPushButton::clicked, this, [this] {
            if (ff_) cancel(); else make(true);
        });
        connect(nameEdit_, &QLineEdit::returnPressed, makeBtn_, &QPushButton::click);

        auto key = [this](QKeySequence seq, auto fn) {
            auto *s = new QShortcut(seq, this);
            connect(s, &QShortcut::activated, this, fn);
            return s;
        };
        key(Qt::Key_Space, [this] { togglePlay(); });
        key(Qt::Key_Left, [this] { seekBy(-5000); });
        key(Qt::Key_Right, [this] { seekBy(5000); });
        key(Qt::SHIFT | Qt::Key_Left, [this] { seekBy(-1000); });
        key(Qt::SHIFT | Qt::Key_Right, [this] { seekBy(1000); });

        watcher_ = new QFileSystemWatcher(clipDirs(), this);
        reloadTimer_ = new QTimer(this);
        reloadTimer_->setSingleShot(true);
        reloadTimer_->setInterval(2000);
        connect(reloadTimer_, &QTimer::timeout, this, [this] { if (!ff_) reload(); });
        connect(watcher_, &QFileSystemWatcher::directoryChanged, reloadTimer_, qOverload<>(&QTimer::start));

        reload();
    }

private:
    void reload() {
        const QString keep = current_.path;
        const QList<Clip> clips = findClips();
        QStringList paths;
        for (const Clip &c : clips) paths << c.path;
        if (paths == shownPaths_) return;
        shownPaths_ = paths;
        clips_ = clips;
        gen_++;
        thumbQueue_.clear();
        QSignalBlocker block(list_);
        list_->clear();
        QPixmap blank(160, 90);
        blank.fill(Qt::darkGray);
        for (int i = 0; i < clips_.size(); i++) {
            auto *it = new QListWidgetItem(QIcon(blank), itemText(clips_[i]));
            it->setToolTip(clips_[i].path);
            list_->addItem(it);
            thumbQueue_ << i;
        }
        const int kept = paths.indexOf(keep);
        if (kept >= 0) list_->setCurrentRow(kept);
        block.unblock();
        if (kept < 0 && !clips_.isEmpty()) list_->setCurrentRow(0);
        if (clips_.isEmpty()) statusLbl_->setText("No clips found in " + clipDirs().join(", "));
        nextThumb();
    }

    QString itemText(const Clip &c) const {
        QString t = whenText(c.time) + "\n" + sizeText(c.size);
        const auto d = durations_.constFind(c.path + c.time.toString(Qt::ISODate));
        if (d != durations_.cend()) t += ", " + fmtTime(*d);
        return t;
    }

    void nextThumb() {
        if (thumbQueue_.isEmpty()) return;
        const int i = thumbQueue_.takeFirst();
        const int gen = gen_;
        const Clip c = clips_[i];
        const QString key = c.path + c.time.toString(Qt::ISODate);
        const QString thumb = cacheDir_ + "/" + QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha1).toHex() + ".jpg";
        auto finishThumb = [this, i, gen, thumb] {
            if (gen != gen_) return;
            if (QFile::exists(thumb)) list_->item(i)->setIcon(QIcon(thumb));
            nextThumb();
        };
        auto makeThumb = [this, c, thumb, gen, finishThumb] {
            if (gen != gen_) return;
            if (QFile::exists(thumb)) { finishThumb(); return; }
            auto *p = new QProcess(this);
            connect(p, &QProcess::finished, this, [p, finishThumb] { p->deleteLater(); finishThumb(); });
            p->start("ffmpeg", {"-nostdin", "-v", "error", "-sseof", "-3", "-i", c.path, "-frames:v", "1",
                                "-vf", "scale=320:-2", "-q:v", "4", "-y", thumb});
        };
        if (durations_.contains(key)) { makeThumb(); return; }
        auto *p = new QProcess(this);
        connect(p, &QProcess::finished, this, [this, p, i, gen, key, makeThumb] {
            p->deleteLater();
            if (gen != gen_) return;
            const Probe pr = parseProbe(p->readAllStandardOutput());
            if (pr.durationMs > 0) {
                durations_[key] = pr.durationMs;
                list_->item(i)->setText(itemText(clips_[i]));
            }
            makeThumb();
        });
        p->start("ffprobe", probeArgs(c.path));
    }

    void selectRow(int row) {
        if (row < 0 || row >= clips_.size() || ff_) return;
        current_ = clips_[row];
        probe_ = probe(current_.path);
        statusLbl_->clear();
        nameEdit_->clear();
        if (probe_.durationMs <= 0) {
            infoLbl_->setText("Could not read this clip.");
            makeBtn_->setEnabled(false);
            return;
        }
        durations_[current_.path + current_.time.toString(Qt::ISODate)] = probe_.durationMs;
        list_->item(row)->setText(itemText(current_));
        out_ = probe_.durationMs;
        in_ = out_ > kHighMaxMs ? out_ - kHighMaxMs : 0;
        defaultTrim_ = in_ > 0;
        micBox_->setVisible(probe_.audioTracks >= 2);
        timeline_->setDuration(probe_.durationMs);
        timeline_->setPosition(in_);
        pendingSeek_ = in_;
        player_->setSource(QUrl::fromLocalFile(current_.path));
        updateInfo();
        if (!selftestDir_.isEmpty() && !selftestStarted_) {
            selftestStarted_ = true;
            audio_->setMuted(true);
            QTimer::singleShot(1500, this, [this] { selftestDrag(true); });
        }
    }

    void selftestDrag(bool start) {
        player_->play();
        QTimer::singleShot(800, this, [this, start] {
            const bool wasPlaying = player_->playbackState() == QMediaPlayer::PlayingState;
            const qint64 before = start ? in_ : out_;
            const QPointF at(timeline_->handleX(start), timeline_->height() / 2.0);
            const QPointF to = at + QPointF(start ? 60 : -40, 0);
            auto send = [this](QEvent::Type type, QPointF pos, Qt::MouseButtons buttons) {
                QMouseEvent e(type, pos, timeline_->mapToGlobal(pos), Qt::LeftButton, buttons, Qt::NoModifier);
                QCoreApplication::sendEvent(timeline_, &e);
            };
            send(QEvent::MouseButtonPress, at, Qt::LeftButton);
            send(QEvent::MouseMove, to, Qt::LeftButton);
            send(QEvent::MouseButtonRelease, to, Qt::NoButton);
            QTimer::singleShot(300, this, [this, start, before, wasPlaying] {
                QTextStream(stdout) << (start ? "start" : "end") << " handle " << fmtTime(before, true) << " -> "
                                    << fmtTime(start ? in_ : out_, true) << ", playing before " << wasPlaying
                                    << ", playing after " << (player_->playbackState() == QMediaPlayer::PlayingState)
                                    << ", playhead " << fmtTime(player_->position(), true) << "\n";
                if (start) {
                    selftestDrag(false);
                    return;
                }
                in_ = std::max<qint64>(0, probe_.durationMs - 5000);
                out_ = probe_.durationMs;
                defaultTrim_ = false;
                nameEdit_->setText(qEnvironmentVariable("CLIPSIG_SELFTEST_NAME"));
                updateInfo();
                make(true);
            });
        });
    }

    void scrub(qint64 ms, bool pause) {
        if (pause && player_->playbackState() == QMediaPlayer::PlayingState) player_->pause();
        timeline_->setPosition(ms);
        timeLbl_->setText(fmtTime(ms) + " / " + fmtTime(probe_.durationMs));
        scrubTo_ = ms;
        if (!scrubTimer_->isActive()) scrubTimer_->start();
    }

    void togglePlay() {
        if (player_->playbackState() == QMediaPlayer::PlayingState) player_->pause(); else player_->play();
    }

    void seekBy(qint64 ms) {
        player_->setPosition(std::clamp<qint64>(player_->position() + ms, 0, probe_.durationMs));
    }

    QString defaultName() const {
        return QString("clip-%1-%2-to-%3")
            .arg(kEnglish.toString(current_.time, "d-MMM-HH-mm").toLower(), fileTag(in_), fileTag(out_));
    }

    QString chosenName() const {
        QString n = nameEdit_->text().trimmed();
        n.replace(QRegularExpression("[/\\x00-\\x1f]"), "-");
        n.remove(QRegularExpression("\\.mp4$", QRegularExpression::CaseInsensitiveOption));
        while (n.startsWith('.')) n.remove(0, 1);
        return n.isEmpty() ? defaultName() : n;
    }

    void updateInfo() {
        rangeLbl_->setText(QString("Start <b>%1</b> &nbsp; End <b>%2</b> &nbsp; Drag the handles on the timeline to trim.")
                               .arg(fmtTime(in_, true), fmtTime(out_, true)));
        timeline_->setRange(in_, out_);
        nameEdit_->setPlaceholderText(defaultName());
        const qint64 len = out_ - in_;
        const int side = std::min({probe_.width, probe_.height, kShortSide});
        QString t;
        bool ok = true;
        if (len <= 0) {
            t = "End is before start.";
            ok = false;
        } else if (len <= kHighMaxMs) {
            t = QString("%1 selected. Signal sends it at %2p, the most it sends.").arg(fmtTime(len)).arg(side);
            if (defaultTrim_) t += " The clip is longer than 6:00, so this is its last 6:00.";
        } else if (len <= kMaxMs) {
            t = QString("<span style='color:#d97a00'>%1 selected. Over 6:00, so Signal drops it to 480p. "
                        "Trim it to 6:00 or less for %2p.</span>").arg(fmtTime(len)).arg(side);
        } else {
            t = QString("<span style='color:#da4453'>%1 selected. Signal refuses videos over 15:00.</span>").arg(fmtTime(len));
            ok = false;
        }
        infoLbl_->setText(t);
        makeBtn_->setEnabled(ok || ff_);
    }

    void make(bool nvenc) {
        QDir().mkpath(outDir_);
        outPath_ = QDir(outDir_).filePath(chosenName() + ".mp4");
        partPath_ = outPath_ + ".part";
        nvenc_ = nvenc;

        QString graph = QString("[0:v:0]scale=w='if(gt(iw,ih),-2,min(iw,%1))':h='if(gt(iw,ih),min(ih,%1),-2)'"
                                ":flags=lanczos:out_range=tv,format=yuv420p[v]").arg(kShortSide);
        QStringList maps{"-map", "[v]"};
        if (probe_.audioTracks >= 2 && micBox_->isChecked()) {
            graph += ";[0:a:0][0:a:1]amix=inputs=2:duration=first:normalize=0,alimiter=limit=0.97:level=false[a]";
            maps << "-map" << "[a]";
        } else if (probe_.audioTracks >= 1) {
            maps << "-map" << "0:a:0";
        }
        QStringList a{"-nostdin", "-hide_banner", "-v", "error", "-y", "-nostats", "-progress", "pipe:1",
                      "-ss", QString::number(in_ / 1000.0, 'f', 3), "-to", QString::number(out_ / 1000.0, 'f', 3),
                      "-i", current_.path, "-filter_complex", graph};
        a << maps;
        if (nvenc)
            a << "-c:v" << "h264_nvenc" << "-preset" << "p7" << "-tune" << "hq" << "-rc" << "vbr"
              << "-cq" << "19" << "-b:v" << "0" << "-spatial-aq" << "1";
        else
            a << "-c:v" << "libx264" << "-preset" << "medium" << "-crf" << "18";
        a << "-profile:v" << "high" << "-color_range" << "tv";
        if (probe_.audioTracks >= 1) a << "-c:a" << "aac" << "-b:a" << "192k" << "-ac" << "2";
        a << "-movflags" << "+faststart" << "-f" << "mp4" << partPath_;

        player_->pause();
        ff_ = new QProcess(this);
        connect(ff_, &QProcess::readyReadStandardOutput, this, [this] {
            while (ff_ && ff_->canReadLine()) {
                const QByteArray line = ff_->readLine().trimmed();
                if (line.startsWith("out_time_us=")) {
                    const qint64 us = line.mid(12).toLongLong();
                    progress_->setValue(int(std::clamp<qint64>(us / 1000 * 1000 / std::max<qint64>(1, out_ - in_), 0, 1000)));
                }
            }
        });
        connect(ff_, &QProcess::finished, this, [this](int code, QProcess::ExitStatus st) { finished(code, st); });
        setBusy(true);
        statusLbl_->setText(nvenc ? "Encoding on the graphics card..." : "Encoding on the processor...");
        ff_->start("ffmpeg", a);
    }

    void cancel() {
        if (!ff_) return;
        cancelled_ = true;
        ff_->kill();
    }

    void finished(int code, QProcess::ExitStatus st) {
        const QString err = QString::fromUtf8(ff_->readAllStandardError()).trimmed();
        ff_->deleteLater();
        ff_ = nullptr;
        setBusy(false);
        if (cancelled_) {
            cancelled_ = false;
            QFile::remove(partPath_);
            statusLbl_->setText("Cancelled.");
            return;
        }
        if (st != QProcess::NormalExit || code != 0) {
            QFile::remove(partPath_);
            if (nvenc_) {
                make(false);
                return;
            }
            statusLbl_->setText("ffmpeg failed:\n" + err.right(1500));
            selftestExit(1);
            return;
        }
        QFile::remove(outPath_);
        QFile::rename(partPath_, outPath_);
        const Probe out = probe(outPath_);
        QGuiApplication::clipboard()->setMimeData(fileMime(outPath_));
        statusLbl_->setText(QString("Saved %1 (%2x%3, %4, %5). It is on the clipboard: "
                                    "open a Signal chat and press Ctrl+V.")
                                .arg(homeShort(outPath_).toHtmlEscaped())
                                .arg(out.width).arg(out.height)
                                .arg(fmtTime(out.durationMs, true), sizeText(QFileInfo(outPath_).size())));
        if (selftestDir_.isEmpty()) QProcess::startDetached("signal-desktop", {});
        selftestExit(0);
    }

    void setBusy(bool busy) {
        progress_->setVisible(busy);
        progress_->setValue(0);
        list_->setEnabled(!busy);
        for (QWidget *w : std::initializer_list<QWidget *>{timeline_, wholeBtn_, micBox_, nameEdit_}) w->setEnabled(!busy);
        makeBtn_->setText(busy ? "Cancel" : "Make for Signal");
        makeBtn_->setIcon(QIcon::fromTheme(busy ? "process-stop" : "document-send"));
        updateInfo();
    }

    void selftestExit(int code) {
        if (selftestDir_.isEmpty()) return;
        QTimer::singleShot(300, this, [this, code] {
            grab().save(QDir(selftestDir_).filePath("window.png"));
            const QMimeData *m = QGuiApplication::clipboard()->mimeData();
            QTextStream(stdout) << "output " << outPath_ << "\nclipboard " << (m ? m->urls().value(0).toString() : "")
                                << "\nstatus " << statusLbl_->text() << "\n";
            qApp->exit(code);
        });
    }

    QListWidget *list_;
    Timeline *timeline_;
    QVideoWidget *video_;
    QAudioOutput *audio_;
    QMediaPlayer *player_;
    QPushButton *playBtn_, *wholeBtn_, *makeBtn_;
    QLabel *timeLbl_, *rangeLbl_, *infoLbl_, *statusLbl_;
    QLineEdit *nameEdit_;
    QCheckBox *micBox_;
    QProgressBar *progress_;
    QFileSystemWatcher *watcher_;
    QTimer *reloadTimer_, *scrubTimer_;
    QProcess *ff_ = nullptr;

    QList<Clip> clips_;
    QStringList shownPaths_;
    QHash<QString, qint64> durations_;
    QList<int> thumbQueue_;
    int gen_ = 0;
    Clip current_;
    Probe probe_;
    qint64 in_ = 0, out_ = 0, pendingSeek_ = -1, scrubTo_ = -1;
    bool defaultTrim_ = false, nvenc_ = true, cancelled_ = false, selftestStarted_ = false;
    QString outDir_, cacheDir_, outPath_, partPath_, selftestDir_;
};

}  // namespace

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    QApplication::setApplicationName("clipsig");
    QApplication::setApplicationDisplayName("Clip to Signal");
    QGuiApplication::setDesktopFileName("clipsig");
    QApplication::setWindowIcon(QIcon::fromTheme("clipsig"));
    MainWindow w;
    w.show();
    return app.exec();
}
