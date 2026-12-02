#include "preview/previewengine.h"
#include "preview/framecache.h"
#ifdef WC_HAVE_LIBAV
#include "preview/avdecoder.h"
#endif

#include <QByteArray>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QStringList>
#include <QTemporaryDir>
#include <QTimer>

#include <algorithm>
#include <cstdlib>

namespace wc {

PreviewEngine::PreviewEngine(QObject* parent)
    : QObject(parent), cache_(new FrameCache(300 * 1024 * 1024)) {
    tempDir_ = new QTemporaryDir(QDir::tempPath() + QStringLiteral("/webmforlintards_preview_XXXXXX"));
    if (tempDir_->isValid()) {
        tempRoot_ = tempDir_->path();
    } else {
        tempRoot_ = QDir::tempPath() + QStringLiteral("/webmforlintards_preview_") +
                    QString::number(static_cast<qulonglong>(QCoreApplication::applicationPid())) +
                    QLatin1Char('_') + QString::number(reinterpret_cast<quintptr>(this), 16);
        QDir().mkpath(tempRoot_);
        QFile::setPermissions(tempRoot_, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                             QFileDevice::ExeOwner);
    }

    burstTimer_ = new QTimer(this);
    burstTimer_->setSingleShot(true);
    burstTimer_->setInterval(60);   // snappier than before
    connect(burstTimer_, &QTimer::timeout, this, [this]() {
        if (!burstRunning_ && !ingestActive_) startBurst(burstCenter_);
    });

    ingestTimer_ = new QTimer(this);
    ingestTimer_->setInterval(16);
    connect(ingestTimer_, &QTimer::timeout, this, &PreviewEngine::ingestTick);
}

PreviewEngine::~PreviewEngine() {
    cancel();
    delete cache_;
    delete tempDir_;
}

void PreviewEngine::setSource(const QString& path, const VideoInfo& info) {
    cancel();

    if (!cacheRoot_.isEmpty()) QDir(cacheRoot_).removeRecursively();
    if (!burstDir_.isEmpty()) QDir(burstDir_).removeRecursively();
    if (!seqDir_.isEmpty()) QDir(seqDir_).removeRecursively();

    sourcePath_ = path;
    info_ = info;
    cache_->clear();
    pendingFrame_ = -1;
    expansion_ = 1;
    rawVf_ = info_.width > 960 ? QStringLiteral("scale=960:-2") : QString();

    const QFileInfo fi(path);
    const QString key = QString::fromLatin1(
        QCryptographicHash::hash((path + QLatin1Char('|') + QString::number(fi.size()) +
                                  QLatin1Char('|') + QString::number(fi.lastModified().toSecsSinceEpoch()))
                                     .toUtf8(),
                                 QCryptographicHash::Md5)
            .toHex());
    cacheRoot_ = tempRoot_ + QLatin1Char('/') + key;
    QDir().mkpath(cacheRoot_);
    QFile::setPermissions(cacheRoot_, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                          QFileDevice::ExeOwner);

    seqDir_ = tempRoot_ + QStringLiteral("/seq");
    QDir().mkpath(seqDir_);
    QFile::setPermissions(seqDir_, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                       QFileDevice::ExeOwner);

#ifdef WC_HAVE_LIBAV
    if (av_) {
        av_->stopDecoder();
        av_->wait();
        av_->deleteLater();
        av_ = nullptr;
    }
    av_ = new AvDecoderThread(path, info, this);
    connect(av_, &AvDecoderThread::frameReady, this, &PreviewEngine::onAvFrame);
    connect(av_, &AvDecoderThread::failed, this, &PreviewEngine::onAvFailed);
    av_->start();
    startSequentialIndex();   // background whole-file pre-index (raw)
#else
    startSequentialIndex();
#endif
}

void PreviewEngine::clear() {
    cancel();
    if (!cacheRoot_.isEmpty()) QDir(cacheRoot_).removeRecursively();
    if (!burstDir_.isEmpty()) QDir(burstDir_).removeRecursively();
    if (!seqDir_.isEmpty()) QDir(seqDir_).removeRecursively();
    sourcePath_.clear();
    info_ = VideoInfo{};
    cache_->clear();
    cacheRoot_.clear();
    burstDir_.clear();
    seqDir_.clear();
}

void PreviewEngine::clearCache() { cache_->clear(); }

void PreviewEngine::setFilterProvider(std::function<QString(double)> fn) {
    filterProvider_ = std::move(fn);
    cache_->clear();
}

void PreviewEngine::setFrameTransform(std::function<QImage(const QImage&, double)> fn) {
    transform_ = std::move(fn);
    cache_->clear();
#ifdef WC_HAVE_LIBAV
    if (av_ && currentFrame_ >= 0) av_->requestFrame(currentFrame_);
#endif
}

QString PreviewEngine::buildVf(double t) const {
    QString vf;
    if (filterProvider_) vf = filterProvider_(t);
    if (info_.width > 960) {
        if (!vf.isEmpty()) vf += QLatin1Char(',');
        vf += QStringLiteral("scale=960:-2");
    }
    return vf;
}

QString PreviewEngine::diskPath(const QString& vf, int frame) const {
    if (cacheRoot_.isEmpty()) return QString();
    const QString h = QString::fromLatin1(
        QCryptographicHash::hash(vf.toUtf8(), QCryptographicHash::Md5).toHex());
    return cacheRoot_ + QLatin1Char('/') + h + QLatin1Char('/') + QString::number(frame) +
           QStringLiteral(".jpg");
}

QString PreviewEngine::seqPath(int frame) const {
    if (seqDir_.isEmpty()) return QString();
    return seqDir_ + QStringLiteral("/f_") +
           QString::number(frame).rightJustified(8, QLatin1Char('0')) + QStringLiteral(".jpg");
}

bool PreviewEngine::loadFromDisk(const QString& vf, int frame, QImage& out) const {
    const QString p = diskPath(vf, frame);
    if (p.isEmpty()) return false;
    const QFileInfo fi(p);
    if (!fi.exists() || !fi.isFile() || fi.isSymLink()) return false;
    if (fi.size() <= 0 || fi.size() > 32LL * 1024 * 1024) return false;
    QImage img(p);
    if (img.isNull()) { QFile::remove(p); return false; }
    out = img;
    return true;
}

bool PreviewEngine::loadSeq(int frame, QImage& out) const {
    const QString p = seqPath(frame);
    if (p.isEmpty()) return false;
    const QFileInfo fi(p);
    if (!fi.exists() || !fi.isFile() || fi.isSymLink()) return false;
    if (fi.size() <= 0 || fi.size() > 32LL * 1024 * 1024) return false;
    // Don't read the file the indexer is actively writing: require it to be a
    // little "old" (sequential writer, so only the newest file is in-flight).
    if (fi.lastModified().msecsTo(QDateTime::currentDateTime()) < 400) return false;
    QImage img(p);
    if (img.isNull()) return false;
    out = img;
    return true;
}

void PreviewEngine::saveToDisk(const QString& vf, int frame, const QImage& img) const {
    const QString p = diskPath(vf, frame);
    if (p.isEmpty() || img.isNull()) return;
    const QString dir = QFileInfo(p).absolutePath();
    QDir().mkpath(dir);
    QFile::setPermissions(dir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    img.save(p, "JPEG", 90);
}

void PreviewEngine::requestFrame(int frame) {
    if (!hasSource()) return;
    if (frame < 0) frame = 0;

    if (cache_->contains(frame)) {
        emit frameReady(frame, cache_->get(frame));
        scheduleBurst(frame);
        return;
    }

#ifdef WC_HAVE_LIBAV
    if (av_) {
        // Prefer the low-res sequential index (raw) and render filters Qt-side:
        // instant once indexed. Otherwise decode in-process.
        QImage seqRaw;
        if (loadSeq(frame, seqRaw)) {
            QImage out = transform_ ? transform_(seqRaw, info_.timeOfFrame(frame)) : seqRaw;
            if (!out.isNull()) {
                cache_->insert(frame, out);
                emit frameReady(frame, out);
                return;
            }
        }
        currentFrame_ = frame;
        av_->requestFrame(frame);
        return;
    }
#endif

    const QString vf = buildVf(info_.timeOfFrame(frame));

    // 1) whole-file pre-index (unfiltered): instant
    if (!rawVf_.isEmpty() || vf.isEmpty()) {
        if (vf == rawVf_) {
            QImage seqImg;
            if (loadSeq(frame, seqImg)) {
                cache_->insert(frame, seqImg);
                emit frameReady(frame, seqImg);
                scheduleBurst(frame);
                return;
            }
        }
    }

    // 2) persistent disk cache
    QImage diskImg;
    if (loadFromDisk(vf, frame, diskImg)) {
        cache_->insert(frame, diskImg);
        emit frameReady(frame, diskImg);
        scheduleBurst(frame);
        return;
    }

    scheduleBurst(frame);
    if (busy_) {
        pendingFrame_ = frame;
        return;
    }
    startDecode(frame);
}

void PreviewEngine::scheduleBurst(int centerFrame) {
#ifdef WC_HAVE_LIBAV
    if (av_) return;   // in-process decoder handles display directly
#endif
    if (std::abs(centerFrame - burstCenter_) > 2) expansion_ = 1;
    burstCenter_ = centerFrame;
    if (burstTimer_ && !burstRunning_ && !ingestActive_) burstTimer_->start();
}

void PreviewEngine::startDecode(int frame) {
    busy_ = true;
    currentFrame_ = frame;

    if (proc_) {
        proc_->disconnect(this);
        proc_->deleteLater();
        proc_ = nullptr;
    }
    proc_ = new QProcess(this);
    proc_->setProgram(ffmpegPath_);

    const QString vf = buildVf(info_.timeOfFrame(frame));
    currentVf_ = vf;

    QStringList args;
    args << "-loglevel" << "error"
         << "-ss" << QString::number(info_.timeOfFrame(frame), 'f', 6)
         << "-i" << sourcePath_;
    if (!vf.isEmpty()) args << "-vf" << vf;
    args << "-frames:v" << "1"
         << "-f" << "image2pipe"
         << "-vcodec" << "mjpeg"
         << "-q:v" << "4"
         << "-";
    proc_->setArguments(args);
    proc_->setProcessChannelMode(QProcess::SeparateChannels);
    connect(proc_, &QProcess::finished, this, &PreviewEngine::onProcFinished);
    proc_->start();
}

void PreviewEngine::onProcFinished(int exitCode, QProcess::ExitStatus status) {
    QByteArray data;
    if (proc_) data = proc_->readAllStandardOutput();

    const int decodedFrame = currentFrame_;
    const QString vf = currentVf_;
    if (proc_) {
        proc_->disconnect(this);
        proc_->deleteLater();
        proc_ = nullptr;
    }
    busy_ = false;

    if (status == QProcess::NormalExit && exitCode == 0 && !data.isEmpty()) {
        QImage img = QImage::fromData(data, "JPEG");
        if (!img.isNull()) {
            cache_->insert(decodedFrame, img);
            saveToDisk(vf, decodedFrame, img);
            emit frameReady(decodedFrame, img);
        }
    } else if (!data.isEmpty() && exitCode != 0) {
        emit error(tr("Failed to decode preview frame %1").arg(decodedFrame));
    }

    if (pendingFrame_ >= 0) {
        const int next = pendingFrame_;
        pendingFrame_ = -1;
        startDecode(next);
    }
}

void PreviewEngine::startBurst(int centerFrame) {
#ifdef WC_HAVE_LIBAV
    if (av_) return;
#endif
    if (!hasSource() || burstRunning_ || ingestActive_) return;
    const long long total = info_.frameCount();
    if (total <= 1) return;

    const int radius = static_cast<int>(std::max<long long>(1, total / 20));  // ~5%
    const int baseCount = std::min(2 * radius + 1, 80);
    int count = std::min(baseCount * expansion_, 320);
    int start = centerFrame - count / 2;
    start = std::clamp(start, 0, static_cast<int>(std::max<long long>(0, total - count)));
    burstStart_ = start;
    burstCount_ = count;
    burstDone_ = false;

    burstDir_ = tempRoot_ + QStringLiteral("/burst");
    QDir dir(burstDir_);
    if (!dir.exists()) QDir().mkpath(burstDir_);
    QFile::setPermissions(burstDir_, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                         QFileDevice::ExeOwner);
    for (const QString& f : dir.entryList({QStringLiteral("f_*.jpg")}, QDir::Files))
        QFile::remove(dir.filePath(f));

    burstVf_ = buildVf(info_.timeOfFrame(start));

    QStringList args;
    args << "-loglevel" << "error"
         << "-ss" << QString::number(info_.timeOfFrame(start), 'f', 6)
         << "-i" << sourcePath_;
    if (!burstVf_.isEmpty()) args << "-vf" << burstVf_;
    args << "-frames:v" << QString::number(count)
         << "-f" << "image2"
         << "-vcodec" << "mjpeg"
         << "-q:v" << "5"
         << "-start_number" << "0"
         << dir.filePath(QStringLiteral("f_%05d.jpg"));

    if (burstProc_) {
        burstProc_->disconnect(this);
        burstProc_->deleteLater();
    }
    burstProc_ = new QProcess(this);
    QString program = ffmpegPath_;
#ifdef Q_OS_UNIX
    program = QStringLiteral("nice");
    args.prepend(ffmpegPath_);
    args.prepend(QStringLiteral("10"));   // gentle, but not starved
    args.prepend(QStringLiteral("-n"));
#endif
    burstProc_->setProgram(program);
    burstProc_->setArguments(args);
    burstProc_->setProcessChannelMode(QProcess::SeparateChannels);
    connect(burstProc_, &QProcess::finished, this, &PreviewEngine::onBurstFinished);
    burstRunning_ = true;
    emit indexingActive(true);
    burstProc_->start();
}

void PreviewEngine::onBurstFinished(int exitCode, QProcess::ExitStatus status) {
    Q_UNUSED(exitCode);
    Q_UNUSED(status);
    if (burstProc_) {
        burstProc_->disconnect(this);
        burstProc_->deleteLater();
        burstProc_ = nullptr;
    }
    burstRunning_ = false;
    burstDone_ = true;

    // Ingest asynchronously in small chunks so the UI never blocks.
    ingestStart_ = burstStart_;
    ingestNext_ = 0;
    ingestCount_ = burstCount_;
    ingestVf_ = burstVf_;
    ingestActive_ = true;
    if (ingestTimer_) ingestTimer_->start();
}

void PreviewEngine::ingestTick() {
    if (!ingestActive_) return;
    QDir dir(burstDir_);
    int processed = 0;
    while (processed < 4 && ingestNext_ < ingestCount_) {
        const QString name = QStringLiteral("f_%1.jpg").arg(ingestNext_, 5, 10, QLatin1Char('0'));
        const QString p = dir.filePath(name);
        if (!QFile::exists(p)) {
            if (burstDone_) { ++ingestNext_; continue; }
            break;
        }
        const QFileInfo fi(p);
        if (fi.isFile() && !fi.isSymLink() && fi.size() > 0 && fi.size() <= 32LL * 1024 * 1024) {
            QImage img(p);
            if (!img.isNull()) {
                const int frame = ingestStart_ + ingestNext_;
                if (!cache_->contains(frame)) cache_->insert(frame, img);
                saveToDisk(ingestVf_, frame, img);
            }
        }
        QFile::remove(p);
        ++ingestNext_;
        ++processed;
    }

    if (ingestNext_ >= ingestCount_) {
        for (const QString& f : dir.entryList({QStringLiteral("f_*.jpg")}, QDir::Files))
            QFile::remove(dir.filePath(f));
        if (ingestTimer_) ingestTimer_->stop();
        ingestActive_ = false;
        emit indexingActive(false);

        if (!busy_ && pendingFrame_ < 0) {
            if (burstCenter_ == currentFrame_ && expansion_ < 4) ++expansion_;
            if (burstTimer_) burstTimer_->start(30);
        }
    }
}

void PreviewEngine::startSequentialIndex() {
    if (!hasSource() || seqDir_.isEmpty()) return;
#ifdef WC_HAVE_LIBAV
    const bool avMode = (av_ != nullptr);
#else
    const bool avMode = false;
#endif
    // In-process mode renders filters Qt-side, so the raw index is always useful.
    // In subprocess fallback it only helps when no filter chain is active.
    if (!avMode && filterProvider_) {
        const QString f0 = filterProvider_(0.0);
        if (!f0.isEmpty()) return;
    }

    QDir sd(seqDir_);
    if (!sd.exists()) QDir().mkpath(seqDir_);
    for (const QString& f : sd.entryList({QStringLiteral("f_*.jpg")}, QDir::Files))
        QFile::remove(sd.filePath(f));

    const QString seqVf = info_.width > 640 ? QStringLiteral("scale=640:-2") : QString();

    QStringList args;
    args << "-loglevel" << "error"
         << "-i" << sourcePath_;
    if (!seqVf.isEmpty()) args << "-vf" << seqVf;
    args << "-f" << "image2"
         << "-vcodec" << "mjpeg"
         << "-q:v" << "7"
         << "-start_number" << "0"
         << sd.filePath(QStringLiteral("f_%08d.jpg"));

    if (indexProc_) {
        indexProc_->disconnect(this);
        indexProc_->deleteLater();
    }
    indexProc_ = new QProcess(this);
    QString program = ffmpegPath_;
#ifdef Q_OS_UNIX
    program = QStringLiteral("nice");
    args.prepend(ffmpegPath_);
    args.prepend(QStringLiteral("19"));
    args.prepend(QStringLiteral("-n"));
#endif
    indexProc_->setProgram(program);
    indexProc_->setArguments(args);
    indexProc_->setProcessChannelMode(QProcess::SeparateChannels);
    connect(indexProc_, &QProcess::finished, this, &PreviewEngine::onIndexFinished);
    seqIndexing_ = true;
    emit indexingActive(true);
    indexProc_->start();
}

void PreviewEngine::onIndexFinished(int exitCode, QProcess::ExitStatus status) {
    Q_UNUSED(exitCode);
    Q_UNUSED(status);
    if (indexProc_) {
        indexProc_->disconnect(this);
        indexProc_->deleteLater();
        indexProc_ = nullptr;
    }
    seqIndexing_ = false;
    emit indexingActive(false);
}

#ifdef WC_HAVE_LIBAV
void PreviewEngine::onAvFrame(int frame, const QImage& raw) {
    QImage img = transform_ ? transform_(raw, info_.timeOfFrame(frame)) : raw;
    if (img.isNull()) return;
    cache_->insert(frame, img);
    if (frame == currentFrame_) emit frameReady(frame, img);
}

void PreviewEngine::onAvFailed(const QString& message) {
    emit error(message);
    // Fall back to the subprocess preview path.
    if (av_) {
        av_->stopDecoder();
        av_->wait();
        av_->deleteLater();
        av_ = nullptr;
    }
    startSequentialIndex();
    if (currentFrame_ >= 0) requestFrame(currentFrame_);
}
#endif

void PreviewEngine::cancel() {
    pendingFrame_ = -1;
    if (burstTimer_) burstTimer_->stop();
    if (ingestTimer_) ingestTimer_->stop();
    ingestActive_ = false;

    auto kill = [](QProcess*& p) {
        if (!p) return;
        QObject::disconnect(p, nullptr, nullptr, nullptr);
        if (p->state() != QProcess::NotRunning) {
            p->kill();
            p->waitForFinished(500);
        }
        p->deleteLater();
        p = nullptr;
    };
    kill(proc_);
    kill(burstProc_);
    kill(indexProc_);

#ifdef WC_HAVE_LIBAV
    if (av_) {
        av_->stopDecoder();
        av_->wait();
        av_->deleteLater();
        av_ = nullptr;
    }
#endif

    burstRunning_ = false;
    seqIndexing_ = false;
    busy_ = false;
    currentFrame_ = -1;
}

} // namespace wc
