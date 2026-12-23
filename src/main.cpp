#include <QApplication>
#include <QAudioOutput>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMediaPlayer>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QQmlComponent>
#include <QQuickWidget>
#include <QRegularExpression>
#include <QShortcut>
#include <QStandardPaths>
#include <QTextStream>
#include <QTimer>
#include <QVBoxLayout>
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
constexpr int kMinCrop = 160;

const QStringList kVideoGlobs{"*.mkv", "*.mp4", "*.webm", "*.mov", "*.flv"};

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

Clip clipAt(const QFileInfo &fi) { return {fi.absoluteFilePath(), fi.lastModified(), fi.size()}; }

Clip newestClip() {
    Clip newest;
    for (const QString &d : clipDirs()) {
        const auto files = QDir(d).entryInfoList(kVideoGlobs, QDir::Files);
        for (const QFileInfo &fi : files)
            if (newest.path.isEmpty() || fi.lastModified() > newest.time) newest = clipAt(fi);
    }
    return newest;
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
            for (const auto &d : so["side_data_list"].toArray())
                if (d.toObject()["rotation"].toInt() % 180 != 0) std::swap(r.width, r.height);
        }
    }
    return r;
}

QStringList probeArgs(const QString &path) {
    return {"-v", "error", "-show_entries", "format=duration:stream=codec_type,width,height:stream_side_data=rotation", "-of", "json", path};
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
        setFocusPolicy(Qt::ClickFocus);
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

// Lies over the picture: its edges and corners are dragged to crop, its inside to move the crop.
class CropFrame : public QWidget {
public:
    std::function<void()> onChange;

    CropFrame() {
        setMouseTracking(true);
        setFocusPolicy(Qt::ClickFocus);
    }
    void setPicture(QSize s) {
        picture_ = s;
        reset();
    }
    void reset() {
        ratio_ = {};
        crop_ = QRect(QPoint(0, 0), picture_);
        update();
    }
    // Crops to the largest centred area of this ratio and holds the ratio while dragging. An empty
    // ratio keeps the crop and lets it take any shape.
    void setRatio(QSize ratio) {
        ratio_ = ratio;
        if (ratio_.isEmpty() || picture_.isEmpty()) return;
        fitRatio(QRect(QPoint(0, 0), picture_), {}, picture_.width());
        update();
    }
    QSize picture() const { return picture_; }
    QRect crop() const { return crop_; }
    bool cropped() const { return crop_.size() != picture_; }
    QRectF frame() const { return QRectF(origin() + QPointF(crop_.topLeft()) * scale(), QSizeF(crop_.size()) * scale()); }

protected:
    void paintEvent(QPaintEvent *) override {
        if (picture_.isEmpty()) return;
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QRectF f = frame();
        const QColor c = palette().color(QPalette::Active, QPalette::Highlight);
        if (cropped()) {
            QPainterPath shade;
            shade.addRect(QRectF(origin(), QSizeF(picture_) * scale()));
            shade.addRect(f);
            p.fillPath(shade, QColor(0, 0, 0, 170));
            p.setPen(c);
            p.drawRect(f);
        }

        const qreal len = 26, w = 5;
        const QPointF mid = f.center() - QPointF(len, len) / 2;
        QPainterPath b;
        b.setFillRule(Qt::WindingFill);
        for (const qreal x : {f.left(), mid.x(), f.right() - len}) {
            b.addRect(QRectF(x, f.top(), len, w));
            b.addRect(QRectF(x, f.bottom() - w, len, w));
        }
        for (const qreal y : {f.top(), mid.y(), f.bottom() - len}) {
            b.addRect(QRectF(f.left(), y, w, len));
            b.addRect(QRectF(f.right() - w, y, w, len));
        }
        p.setPen(QPen(QColor(0, 0, 0, 140), 1));
        p.setBrush(c);
        p.drawPath(b.simplified());
    }

    void mousePressEvent(QMouseEvent *e) override {
        if (e->button() != Qt::LeftButton || picture_.isEmpty()) return;
        grabbedAt_ = e->position();
        grabbed_ = crop_;
        edges_ = edgesAt(grabbedAt_);
        moving_ = !edges_ && cropped() && frame().contains(grabbedAt_);
    }
    void mouseMoveEvent(QMouseEvent *e) override {
        if (edges_ || moving_) dragBy((e->position() - grabbedAt_) / scale());
        else setCursor(cursorAt(e->position()));
    }
    void mouseReleaseEvent(QMouseEvent *) override {
        edges_ = {};
        moving_ = false;
    }

private:
    qreal scale() const { return std::min(qreal(width()) / picture_.width(), qreal(height()) / picture_.height()); }
    QPointF origin() const {
        const QSizeF s = QSizeF(picture_) * scale();
        return QPointF(width() - s.width(), height() - s.height()) / 2;
    }

    Qt::Edges edgesAt(QPointF at) const {
        const QRectF f = frame();
        const qreal left = std::abs(at.x() - f.left()), right = std::abs(at.x() - f.right());
        const qreal top = std::abs(at.y() - f.top()), bottom = std::abs(at.y() - f.bottom());
        const qreal near = 12, corner = 28;
        if (!f.adjusted(-near, -near, near, near).contains(at)) return {};
        const bool onX = std::min(left, right) <= near, onY = std::min(top, bottom) <= near;
        Qt::Edges e;
        if (onX || (onY && std::min(left, right) <= corner)) e |= left < right ? Qt::LeftEdge : Qt::RightEdge;
        if (onY || (onX && std::min(top, bottom) <= corner)) e |= top < bottom ? Qt::TopEdge : Qt::BottomEdge;
        return e;
    }

    Qt::CursorShape cursorAt(QPointF at) const {
        if (picture_.isEmpty()) return Qt::ArrowCursor;
        const Qt::Edges e = edgesAt(at);
        if (e == (Qt::LeftEdge | Qt::TopEdge) || e == (Qt::RightEdge | Qt::BottomEdge)) return Qt::SizeFDiagCursor;
        if (e == (Qt::RightEdge | Qt::TopEdge) || e == (Qt::LeftEdge | Qt::BottomEdge)) return Qt::SizeBDiagCursor;
        if (e) return e & (Qt::LeftEdge | Qt::RightEdge) ? Qt::SizeHorCursor : Qt::SizeVerCursor;
        return cropped() && frame().contains(at) ? Qt::SizeAllCursor : Qt::ArrowCursor;
    }

    // H.264 in yuv420p takes even sizes only, so the crop moves in steps of 2 px.
    static int even(qreal v) { return 2 * qRound(v / 2); }

    // The edges opposite the dragged ones stay put; with none dragged on an axis, its middle does.
    void fitRatio(const QRect &from, Qt::Edges dragged, qreal width) {
        const qreal k = qreal(ratio_.width()) / ratio_.height();
        const int w = picture_.width(), h = picture_.height();
        const int right = from.x() + from.width(), bottom = from.y() + from.height();
        const int roomX = dragged & Qt::LeftEdge ? right : dragged & Qt::RightEdge ? w - from.x() : w;
        const int roomY = dragged & Qt::TopEdge ? bottom : dragged & Qt::BottomEdge ? h - from.y() : h;
        const qreal most = std::min<qreal>(roomX, roomY * k);
        width = std::clamp(width, std::min(std::max<qreal>(kMinCrop, kMinCrop * k), most), most);
        const int cw = std::min(even(width), roomX & ~1), ch = std::min(even(width / k), roomY & ~1);
        const int x = dragged & Qt::LeftEdge ? right - cw
            : dragged & Qt::RightEdge ? from.x()
            : std::clamp(even(from.x() + (from.width() - cw) / 2.0), 0, w - cw);
        const int y = dragged & Qt::TopEdge ? bottom - ch
            : dragged & Qt::BottomEdge ? from.y()
            : std::clamp(even(from.y() + (from.height() - ch) / 2.0), 0, h - ch);
        crop_ = QRect(x, y, cw, ch);
    }

    void dragBy(QPointF d) {
        if (edges_ && !ratio_.isEmpty()) {
            qreal width = 0;
            if (edges_ & (Qt::LeftEdge | Qt::RightEdge))
                width = grabbed_.width() + (edges_ & Qt::LeftEdge ? -d.x() : d.x());
            if (edges_ & (Qt::TopEdge | Qt::BottomEdge)) {
                const qreal height = grabbed_.height() + (edges_ & Qt::TopEdge ? -d.y() : d.y());
                width = std::max(width, height * ratio_.width() / ratio_.height());
            }
            fitRatio(grabbed_, edges_, width);
            update();
            if (onChange) onChange();
            return;
        }
        const int w = picture_.width(), h = picture_.height();
        const int minW = std::min(kMinCrop, grabbed_.width()), minH = std::min(kMinCrop, grabbed_.height());
        int l = grabbed_.x(), t = grabbed_.y(), r = l + grabbed_.width(), b = t + grabbed_.height();
        if (moving_) {
            l = std::clamp(even(l + d.x()), 0, w - grabbed_.width());
            t = std::clamp(even(t + d.y()), 0, h - grabbed_.height());
            r = l + grabbed_.width();
            b = t + grabbed_.height();
        }
        if (edges_ & Qt::LeftEdge) l = std::clamp(even(l + d.x()), 0, r - minW);
        if (edges_ & Qt::RightEdge) r = std::clamp(even(r + d.x()), l + minW, w);
        if (edges_ & Qt::TopEdge) t = std::clamp(even(t + d.y()), 0, b - minH);
        if (edges_ & Qt::BottomEdge) b = std::clamp(even(b + d.y()), t + minH, h);
        crop_ = QRect(l, t, r - l, b - t);
        update();
        if (onChange) onChange();
    }

    QSize picture_{0, 0}, ratio_;
    QRect crop_, grabbed_;
    QPointF grabbedAt_;
    Qt::Edges edges_;
    bool moving_ = false;
};

class MainWindow : public QWidget {
public:
    MainWindow() {
        setWindowTitle("Clip to Signal");
        resize(1080, 820);
        selftestDir_ = qEnvironmentVariable("CLIPSIG_SELFTEST");
        outDir_ = selftestDir_.isEmpty()
            ? QDir(QStandardPaths::writableLocation(QStandardPaths::DownloadLocation)).filePath("clipsig")
            : selftestDir_;

        auto *openBtn = new QPushButton(QIcon::fromTheme("document-open"), "Open...");
        openBtn->setToolTip("Open another video (Ctrl+O)");
        newestBtn_ = new QPushButton("Newest clip");
        clipLbl_ = new QLabel;
        clipLbl_->setTextFormat(Qt::PlainText);
        clipLbl_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        clipRow_ = new QWidget;
        auto *clipRow = new QHBoxLayout(clipRow_);
        clipRow->setContentsMargins(0, 0, 0, 0);
        clipRow->addWidget(openBtn);
        clipRow->addWidget(newestBtn_);
        clipRow->addWidget(clipLbl_, 1);

        // QVideoWidget draws in a native window that no widget can lie over, so the crop frame
        // needs Qt Quick's video output.
        auto *video = new QQuickWidget;
        video->setMinimumSize(640, 360);
        video->setResizeMode(QQuickWidget::SizeRootObjectToView);
        video->setClearColor(Qt::black);
        auto *component = new QQmlComponent(video->engine(), video);
        component->setData("import QtMultimedia\nVideoOutput { endOfStreamPolicy: VideoOutput.KeepLastFrame }", {});
        QObject *output = component->create();
        if (!output) qFatal("Qt Quick's video output did not load: %s", qPrintable(component->errorString()));
        video->setContent({}, component, output);
        crop_ = new CropFrame;
        auto *over = new QVBoxLayout(video);
        over->setContentsMargins(0, 0, 0, 0);
        over->addWidget(crop_);

        audio_ = new QAudioOutput(this);
        player_ = new QMediaPlayer(this);
        player_->setAudioOutput(audio_);
        player_->setVideoOutput(output);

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

        cropLbl_ = new QLabel;
        shapeBox_ = new QComboBox;
        shapeBox_->setToolTip("Crop to an aspect ratio and keep it while dragging");
        shapeBox_->addItem("Any shape", QSize());
        for (const QSize s : {QSize(16, 9), QSize(9, 16), QSize(1, 1), QSize(4, 5), QSize(4, 3), QSize(21, 9)})
            shapeBox_->addItem(QString("%1:%2").arg(s.width()).arg(s.height()), s);
        // As Slippi's Dolphin offers it: "Force 73:60 (Melee)".
        shapeBox_->addItem("Melee (73:60)", QSize(73, 60));
        wholePictureBtn_ = new QPushButton("Whole picture");
        auto *cropRow = new QHBoxLayout;
        cropRow->addWidget(cropLbl_);
        cropRow->addStretch(1);
        cropRow->addWidget(shapeBox_);
        cropRow->addWidget(wholePictureBtn_);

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

        auto *box = new QVBoxLayout(this);
        box->addWidget(clipRow_);
        box->addWidget(video, 1);
        box->addLayout(transport);
        box->addLayout(rangeRow);
        box->addLayout(cropRow);
        box->addWidget(infoLbl_);
        box->addLayout(nameRow);
        box->addLayout(makeRow);
        box->addWidget(progress_);
        box->addWidget(statusLbl_);

        for (QPushButton *b : {openBtn, newestBtn_, playBtn_, wholeBtn_, wholePictureBtn_}) b->setFocusPolicy(Qt::NoFocus);
        shapeBox_->setFocusPolicy(Qt::NoFocus);
        crop_->setFocus();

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

        crop_->onChange = [this] { updateInfo(); };

        connect(openBtn, &QPushButton::clicked, this, [this] { chooseClip(); });
        connect(newestBtn_, &QPushButton::clicked, this, [this] { openClip(newestClip()); });
        connect(shapeBox_, &QComboBox::activated, this, [this] {
            crop_->setRatio(shapeBox_->currentData().toSize());
            updateInfo();
        });
        connect(wholePictureBtn_, &QPushButton::clicked, this, [this] {
            crop_->reset();
            shapeBox_->setCurrentIndex(0);
            updateInfo();
        });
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
        key(QKeySequence::Open, [this] { chooseClip(); });
        key(Qt::Key_Space, [this] { togglePlay(); });
        key(Qt::Key_Left, [this] { seekBy(-5000); });
        key(Qt::Key_Right, [this] { seekBy(5000); });
        key(Qt::SHIFT | Qt::Key_Left, [this] { seekBy(-1000); });
        key(Qt::SHIFT | Qt::Key_Right, [this] { seekBy(1000); });

        watcher_ = new QFileSystemWatcher(clipDirs(), this);
        newestTimer_ = new QTimer(this);
        newestTimer_->setSingleShot(true);
        newestTimer_->setInterval(2000);
        connect(newestTimer_, &QTimer::timeout, this, [this] { checkNewest(); });
        connect(watcher_, &QFileSystemWatcher::directoryChanged, newestTimer_, qOverload<>(&QTimer::start));

        makeBtn_->setEnabled(false);
        checkNewest();
    }

private:
    void checkNewest() {
        const Clip newest = newestClip();
        if (current_.path.isEmpty()) openClip(newest);
        newestBtn_->setVisible(!newest.path.isEmpty() && newest.path != current_.path);
        if (current_.path.isEmpty()) statusLbl_->setText("No clips found in " + clipDirs().join(", "));
    }

    void chooseClip() {
        if (ff_) return;
        const QString dir = current_.path.isEmpty() ? clipDirs().first() : QFileInfo(current_.path).path();
        const QString path = QFileDialog::getOpenFileName(this, "Open a video", dir, "Videos (" + kVideoGlobs.join(' ') + ")");
        if (!path.isEmpty()) openClip(clipAt(QFileInfo(path)));
    }

    void openClip(const Clip &clip) {
        if (ff_ || clip.path.isEmpty()) return;
        current_ = clip;
        probe_ = probe(clip.path);
        const bool readable = probe_.durationMs > 0 && probe_.width > 0;
        if (!readable) probe_ = {};
        clipLbl_->setText(QString("%1 (%2, %3)").arg(QFileInfo(clip.path).fileName(), whenText(clip.time), sizeText(clip.size)));
        clipLbl_->setToolTip(clip.path);
        newestBtn_->setVisible(newestClip().path != clip.path);
        statusLbl_->clear();
        nameEdit_->clear();
        out_ = probe_.durationMs;
        in_ = out_ > kHighMaxMs ? out_ - kHighMaxMs : 0;
        defaultTrim_ = in_ > 0;
        micBox_->setVisible(probe_.audioTracks >= 2);
        crop_->setPicture({probe_.width, probe_.height});
        shapeBox_->setCurrentIndex(0);
        timeline_->setDuration(probe_.durationMs);
        timeline_->setPosition(in_);
        timeLbl_->setText(fmtTime(in_) + " / " + fmtTime(probe_.durationMs));
        pendingSeek_ = in_;
        player_->setSource(readable ? QUrl::fromLocalFile(clip.path) : QUrl());
        updateInfo();
        if (!readable) infoLbl_->setText("Could not read this video.");
        if (readable && !selftestDir_.isEmpty() && !selftestStarted_) {
            selftestStarted_ = true;
            audio_->setMuted(true);
            QTimer::singleShot(1500, this, [this] { selftestDrag(true); });
        }
    }

    static void sendDrag(QWidget *w, QPointF from, QPointF by) {
        auto send = [w](QEvent::Type type, QPointF pos, Qt::MouseButtons buttons) {
            QMouseEvent e(type, pos, w->mapToGlobal(pos), Qt::LeftButton, buttons, Qt::NoModifier);
            QCoreApplication::sendEvent(w, &e);
        };
        send(QEvent::MouseButtonPress, from, Qt::LeftButton);
        send(QEvent::MouseMove, from + by, Qt::LeftButton);
        send(QEvent::MouseButtonRelease, from + by, Qt::NoButton);
    }

    QString cropText() const {
        const QRect c = crop_->crop();
        return QString("%1x%2-%3-%4").arg(c.width()).arg(c.height()).arg(c.x()).arg(c.y());
    }

    void selftestCrop() {
        QTextStream out(stdout);
        for (int i = 0; i < shapeBox_->count(); i++) {
            shapeBox_->setCurrentIndex(i);
            emit shapeBox_->activated(i);
            out << shapeBox_->currentText() << " " << cropText() << ", ";
        }
        wholePictureBtn_->click();
        const QRectF f = crop_->frame();
        out << "whole picture " << cropText();
        sendDrag(crop_, QPointF(f.left() + 3, f.center().y()), QPointF(f.width() / 4, 0));
        out << ", left edge dragged " << cropText();
        sendDrag(crop_, f.bottomRight() - QPointF(3, 3), QPointF(-f.width() / 8, -f.height() / 5));
        out << ", bottom right corner dragged " << cropText();
        sendDrag(crop_, crop_->frame().center(), QPointF(-f.width() / 10, f.height() / 20));
        out << ", moved " << cropText() << "\n";
    }

    void selftestDrag(bool start) {
        player_->play();
        QTimer::singleShot(800, this, [this, start] {
            const bool wasPlaying = player_->playbackState() == QMediaPlayer::PlayingState;
            const qint64 before = start ? in_ : out_;
            const QPointF at(timeline_->handleX(start), timeline_->height() / 2.0);
            sendDrag(timeline_, at, QPointF(start ? 60 : -40, 0));
            QTimer::singleShot(300, this, [this, start, before, wasPlaying] {
                QTextStream(stdout) << (start ? "start" : "end") << " handle " << fmtTime(before, true) << " -> "
                                    << fmtTime(start ? in_ : out_, true) << ", playing before " << wasPlaying
                                    << ", playing after " << (player_->playbackState() == QMediaPlayer::PlayingState)
                                    << ", playhead " << fmtTime(player_->position(), true) << "\n";
                if (start) {
                    selftestDrag(false);
                    return;
                }
                selftestCrop();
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
            .arg(kEnglish.toString(current_.time, "d-MMM-HH-mm").toLower(), fileTag(in_), fileTag(out_))
            + (crop_->cropped() ? "-crop-" + cropText() : QString());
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
        const QSize picture = crop_->picture(), crop = crop_->crop().size();
        cropLbl_->setVisible(!picture.isEmpty());
        cropLbl_->setText(crop_->cropped()
            ? QString("Cropped to <b>%1x%2</b> of %3x%4 &nbsp; Drag inside the frame to move it.")
                  .arg(crop.width()).arg(crop.height()).arg(picture.width()).arg(picture.height())
            : QString("Picture <b>%1x%2</b> &nbsp; Drag its edges or corners to crop.").arg(picture.width()).arg(picture.height()));
        shapeBox_->setEnabled(!picture.isEmpty() && !ff_);
        wholePictureBtn_->setEnabled(crop_->cropped() && !ff_);
        timeline_->setRange(in_, out_);
        nameEdit_->setPlaceholderText(defaultName());
        const qint64 len = out_ - in_;
        const int side = std::min({crop.width(), crop.height(), kShortSide});
        QString t;
        bool ok = true;
        if (len <= 0) {
            t = "End is before start.";
            ok = false;
        } else if (len <= kHighMaxMs) {
            t = QString("%1 selected. Signal sends it at %2p%3.").arg(fmtTime(len)).arg(side)
                    .arg(side == kShortSide ? ", the most it sends" : "");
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

        const QRect c = crop_->crop();
        const QString crop = crop_->cropped()
            ? QString("crop=%1:%2:%3:%4,").arg(c.width() & ~1).arg(c.height() & ~1).arg(c.x()).arg(c.y())
            : QString();
        QString graph = "[0:v:0]" + crop + QString("scale=w='if(gt(iw,ih),-2,min(iw,%1))':h='if(gt(iw,ih),min(ih,%1),-2)'"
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
        for (QWidget *w : std::initializer_list<QWidget *>{clipRow_, crop_, timeline_, wholeBtn_, micBox_, nameEdit_}) w->setEnabled(!busy);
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

    QWidget *clipRow_;
    CropFrame *crop_;
    Timeline *timeline_;
    QAudioOutput *audio_;
    QMediaPlayer *player_;
    QPushButton *newestBtn_, *playBtn_, *wholeBtn_, *wholePictureBtn_, *makeBtn_;
    QLabel *clipLbl_, *timeLbl_, *rangeLbl_, *cropLbl_, *infoLbl_, *statusLbl_;
    QLineEdit *nameEdit_;
    QComboBox *shapeBox_;
    QCheckBox *micBox_;
    QProgressBar *progress_;
    QFileSystemWatcher *watcher_;
    QTimer *newestTimer_, *scrubTimer_;
    QProcess *ff_ = nullptr;

    Clip current_;
    Probe probe_;
    qint64 in_ = 0, out_ = 0, pendingSeek_ = -1, scrubTo_ = -1;
    bool defaultTrim_ = false, nvenc_ = true, cancelled_ = false, selftestStarted_ = false;
    QString outDir_, outPath_, partPath_, selftestDir_;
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
