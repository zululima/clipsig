#include <QApplication>
#include <QAudioOutput>
#include <QCheckBox>
#include <QClipboard>
#include <QCryptographicHash>
#include <QDir>
#include <QDrag>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QLocale>
#include <QMediaPlayer>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QProcess>
#include <QProgressBar>
#include <QProxyStyle>
#include <QPushButton>
#include <QShortcut>
#include <QSlider>
#include <QSplitter>
#include <QStandardPaths>
#include <QStyleOptionSlider>
#include <QTextStream>
#include <QTimer>
#include <QVBoxLayout>
#include <QVideoWidget>
#include <algorithm>

namespace {

// Signal Desktop 8.37 re-encodes every video it sends (handleVideoAttachment and the
// videoTranscodingConfiguration defaults in its bundle). For numbers outside its short
// country list, Finland's included: High is 720 px on the shorter side at up to 4 Mbps for
// clips up to 6:00, Standard 480 px at 1 Mbps up to 15:00, and it refuses longer clips.
// It keeps only the first audio track. Its server can change these numbers.
constexpr int kShortSide = 720;
constexpr qint64 kHighMaxMs = 6 * 60 * 1000;
constexpr qint64 kMaxMs = 15 * 60 * 1000;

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

class JumpStyle : public QProxyStyle {
public:
    int styleHint(StyleHint hint, const QStyleOption *opt, const QWidget *w, QStyleHintReturn *ret) const override {
        if (hint == SH_Slider_AbsoluteSetButtons) return Qt::LeftButton;
        return QProxyStyle::styleHint(hint, opt, w, ret);
    }
};

class RangeSlider : public QSlider {
public:
    RangeSlider() : QSlider(Qt::Horizontal) {
        auto *style = new JumpStyle;
        style->setParent(this);
        setStyle(style);
        setMinimumHeight(30);
    }
    void setMarks(qint64 in, qint64 out) {
        in_ = in;
        out_ = out;
        update();
    }

protected:
    void paintEvent(QPaintEvent *e) override {
        QSlider::paintEvent(e);
        if (maximum() <= minimum() || out_ <= in_) return;
        QStyleOptionSlider opt;
        initStyleOption(&opt);
        const QRect groove = style()->subControlRect(QStyle::CC_Slider, &opt, QStyle::SC_SliderGroove, this);
        const QRect handle = style()->subControlRect(QStyle::CC_Slider, &opt, QStyle::SC_SliderHandle, this);
        const int span = groove.width() - handle.width();
        auto x = [&](qint64 v) {
            return groove.x() + handle.width() / 2 + QStyle::sliderPositionFromValue(minimum(), maximum(), int(v), span);
        };
        QPainter p(this);
        p.fillRect(QRect(QPoint(x(in_), height() - 6), QPoint(x(out_), height() - 2)), palette().color(QPalette::Highlight));
    }

private:
    qint64 in_ = 0;
    qint64 out_ = 0;
};

class FileChip : public QLabel {
public:
    FileChip() {
        setCursor(Qt::OpenHandCursor);
        setFrameShape(QFrame::StyledPanel);
        setMargin(8);
        hide();
    }
    void setFile(const QString &path) {
        path_ = path;
        const QFileInfo fi(path);
        setText(QString("<b>%1</b><br>%2, drag me into a Signal chat").arg(fi.fileName().toHtmlEscaped(), sizeText(fi.size())));
        show();
    }

protected:
    void mousePressEvent(QMouseEvent *e) override { start_ = e->position().toPoint(); }
    void mouseMoveEvent(QMouseEvent *e) override {
        if (path_.isEmpty() || !(e->buttons() & Qt::LeftButton)) return;
        if ((e->position().toPoint() - start_).manhattanLength() < QApplication::startDragDistance()) return;
        auto *drag = new QDrag(this);
        drag->setMimeData(fileMime(path_));
        drag->exec(Qt::CopyAction);
    }

private:
    QString path_;
    QPoint start_;
};

class MainWindow : public QWidget {
public:
    MainWindow() {
        setWindowTitle("Clip to Signal");
        resize(1320, 780);
        selftestDir_ = qEnvironmentVariable("CLIPSIG_SELFTEST");
        outDir_ = selftestDir_.isEmpty()
            ? QDir(QStandardPaths::writableLocation(QStandardPaths::DownloadLocation)).filePath("clipsig")
            : selftestDir_;
        cacheDir_ = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + "/thumbs";
        QDir().mkpath(cacheDir_);

        list_ = new QListWidget;
        list_->setIconSize(QSize(160, 90));
        list_->setSpacing(2);
        list_->setMinimumWidth(330);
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
        slider_ = new RangeSlider;
        timeLbl_ = new QLabel("0:00 / 0:00");
        auto *transport = new QHBoxLayout;
        transport->addWidget(playBtn_);
        transport->addWidget(slider_, 1);
        transport->addWidget(timeLbl_);

        inBtn_ = new QPushButton("Start here (I)");
        outBtn_ = new QPushButton("End here (O)");
        wholeBtn_ = new QPushButton("Whole clip");
        inLbl_ = new QLabel;
        outLbl_ = new QLabel;
        auto *marks = new QHBoxLayout;
        marks->addWidget(inBtn_);
        marks->addWidget(inLbl_);
        marks->addSpacing(16);
        marks->addWidget(outBtn_);
        marks->addWidget(outLbl_);
        marks->addStretch(1);
        marks->addWidget(wholeBtn_);

        infoLbl_ = new QLabel;
        infoLbl_->setWordWrap(true);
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
        chip_ = new FileChip;

        auto *right = new QWidget;
        auto *rightBox = new QVBoxLayout(right);
        rightBox->setContentsMargins(0, 0, 0, 0);
        rightBox->addWidget(video_, 1);
        rightBox->addLayout(transport);
        rightBox->addLayout(marks);
        rightBox->addWidget(infoLbl_);
        rightBox->addLayout(makeRow);
        rightBox->addWidget(progress_);
        rightBox->addWidget(statusLbl_);
        rightBox->addWidget(chip_);

        auto *split = new QSplitter;
        split->addWidget(left);
        split->addWidget(right);
        split->setStretchFactor(1, 1);
        auto *box = new QVBoxLayout(this);
        box->addWidget(split);

        for (QPushButton *b : {playBtn_, inBtn_, outBtn_, wholeBtn_, refresh}) b->setFocusPolicy(Qt::NoFocus);

        connect(list_, &QListWidget::currentRowChanged, this, [this](int row) { selectRow(row); });
        connect(refresh, &QPushButton::clicked, this, [this] { reload(); });
        connect(playBtn_, &QPushButton::clicked, this, [this] { togglePlay(); });
        connect(slider_, &QSlider::sliderMoved, player_, &QMediaPlayer::setPosition);
        connect(slider_, &QSlider::sliderPressed, this, [this] { player_->setPosition(slider_->value()); });
        connect(player_, &QMediaPlayer::positionChanged, this, [this](qint64 pos) {
            if (!slider_->isSliderDown()) slider_->setValue(int(pos));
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
        connect(inBtn_, &QPushButton::clicked, this, [this] { setIn(player_->position()); });
        connect(outBtn_, &QPushButton::clicked, this, [this] { setOut(player_->position()); });
        connect(wholeBtn_, &QPushButton::clicked, this, [this] {
            in_ = 0;
            out_ = probe_.durationMs;
            defaultTrim_ = false;
            updateInfo();
        });
        connect(makeBtn_, &QPushButton::clicked, this, [this] {
            if (ff_) cancel(); else make(true);
        });

        auto key = [this](QKeySequence seq, auto fn) {
            connect(new QShortcut(seq, this), &QShortcut::activated, this, fn);
        };
        key(Qt::Key_Space, [this] { togglePlay(); });
        key(Qt::Key_I, [this] { setIn(player_->position()); });
        key(Qt::Key_O, [this] { setOut(player_->position()); });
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
        chip_->hide();
        statusLbl_->clear();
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
        slider_->setRange(0, int(probe_.durationMs));
        pendingSeek_ = in_;
        player_->setSource(QUrl::fromLocalFile(current_.path));
        updateInfo();
        if (!selftestDir_.isEmpty() && !selftestStarted_) {
            selftestStarted_ = true;
            QTimer::singleShot(1500, this, [this] {
                in_ = std::max<qint64>(0, probe_.durationMs - 5000);
                out_ = probe_.durationMs;
                defaultTrim_ = false;
                updateInfo();
                make(true);
            });
        }
    }

    void togglePlay() {
        if (player_->playbackState() == QMediaPlayer::PlayingState) player_->pause(); else player_->play();
    }

    void seekBy(qint64 ms) {
        player_->setPosition(std::clamp<qint64>(player_->position() + ms, 0, probe_.durationMs));
    }

    void setIn(qint64 ms) {
        in_ = ms;
        if (out_ <= in_) out_ = probe_.durationMs;
        defaultTrim_ = false;
        updateInfo();
    }

    void setOut(qint64 ms) {
        out_ = ms;
        if (in_ >= out_) in_ = 0;
        defaultTrim_ = false;
        updateInfo();
    }

    void updateInfo() {
        inLbl_->setText("<b>" + fmtTime(in_, true) + "</b>");
        outLbl_->setText("<b>" + fmtTime(out_, true) + "</b>");
        slider_->setMarks(in_, out_);
        const qint64 len = out_ - in_;
        const int side = std::min({probe_.width, probe_.height, kShortSide});
        QString t;
        bool ok = true;
        if (len <= 0) {
            t = "End is before start.";
            ok = false;
        } else if (len <= kHighMaxMs) {
            t = QString("%1 selected. Signal sends it at %2p, the most it sends.").arg(fmtTime(len)).arg(side);
            if (defaultTrim_) t += " The clip is longer than 6:00, so this is its last 6:00; Start here and End here change that.";
        } else if (len <= kMaxMs) {
            t = QString("<span style='color:#d97a00'>%1 selected. Over 6:00, so Signal drops it to 480p. "
                        "Set Start and End within 6:00 for %2p.</span>").arg(fmtTime(len)).arg(side);
        } else {
            t = QString("<span style='color:#da4453'>%1 selected. Signal refuses videos over 15:00.</span>").arg(fmtTime(len));
            ok = false;
        }
        infoLbl_->setText(t);
        makeBtn_->setEnabled(ok || ff_);
    }

    void make(bool nvenc) {
        QDir().mkpath(outDir_);
        const QString name = QString("clip-%1-%2-to-%3.mp4")
                                 .arg(kEnglish.toString(current_.time, "d-MMM-HH-mm").toLower(), fileTag(in_), fileTag(out_));
        outPath_ = QDir(outDir_).filePath(name);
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
        chip_->setFile(outPath_);
        statusLbl_->setText(QString("Ready: %1x%2, %3, %4, in %5. It is on the clipboard: open a Signal chat and press Ctrl+V, "
                                    "or drag the file below into it.")
                                .arg(out.width).arg(out.height).arg(fmtTime(out.durationMs, true),
                                     sizeText(QFileInfo(outPath_).size()), outDir_));
        if (selftestDir_.isEmpty()) QProcess::startDetached("signal-desktop", {});
        selftestExit(0);
    }

    void setBusy(bool busy) {
        progress_->setVisible(busy);
        progress_->setValue(0);
        list_->setEnabled(!busy);
        for (QWidget *w : std::initializer_list<QWidget *>{inBtn_, outBtn_, wholeBtn_, micBox_}) w->setEnabled(!busy);
        makeBtn_->setText(busy ? "Cancel" : "Make for Signal");
        makeBtn_->setIcon(QIcon::fromTheme(busy ? "process-stop" : "document-send"));
        if (busy) chip_->hide();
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
    RangeSlider *slider_;
    QVideoWidget *video_;
    QAudioOutput *audio_;
    QMediaPlayer *player_;
    QPushButton *playBtn_, *inBtn_, *outBtn_, *wholeBtn_, *makeBtn_;
    QLabel *timeLbl_, *inLbl_, *outLbl_, *infoLbl_, *statusLbl_;
    QCheckBox *micBox_;
    QProgressBar *progress_;
    FileChip *chip_;
    QFileSystemWatcher *watcher_;
    QTimer *reloadTimer_;
    QProcess *ff_ = nullptr;

    QList<Clip> clips_;
    QStringList shownPaths_;
    QHash<QString, qint64> durations_;
    QList<int> thumbQueue_;
    int gen_ = 0;
    Clip current_;
    Probe probe_;
    qint64 in_ = 0, out_ = 0, pendingSeek_ = -1;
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
