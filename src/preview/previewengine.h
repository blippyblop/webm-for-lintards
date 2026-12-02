#pragma once
// Preview engine: per-seek ffmpeg decode is inherently slow, so we
//  - keep a secure transient decoded-frame cache (memory + disk),
//  - pre-index the whole clip at low resolution in the background (nice'd),
//  - prefetch windows around the cursor (expanding while idle),
//  - ingest prefetched frames in small chunks on the UI thread (no freezes).

#include "core/videoinfo.h"

#include <QObject>
#include <QImage>
#include <QProcess>
#include <QString>

#include <functional>

class QTimer;
class QTemporaryDir;

namespace wc {

class FrameCache;
#ifdef WC_HAVE_LIBAV
class AvDecoderThread;
#endif

class PreviewEngine : public QObject {
    Q_OBJECT
public:
    explicit PreviewEngine(QObject* parent = nullptr);
    ~PreviewEngine() override;

    void setFfmpegPath(const QString& path) { ffmpegPath_ = path; }
    void setSource(const QString& path, const VideoInfo& info);
    void clear();

    void requestFrame(int frame);
    void cancel();
    void clearCache();

    void setFilterProvider(std::function<QString(double)> fn);
    // Optional Qt-side render of filters applied to raw decoded frames (used
    // together with in-process decoding).
    void setFrameTransform(std::function<QImage(const QImage&, double)> fn);

    bool hasSource() const { return !sourcePath_.isEmpty(); }
    double frameToSeconds(int frame) const { return info_.timeOfFrame(frame); }
    int secondsToFrame(double s) const { return info_.frameAt(s); }

signals:
    void frameReady(int frame, const QImage& image);
    void error(const QString& message);
    void indexingActive(bool active);

private slots:
    void onProcFinished(int exitCode, QProcess::ExitStatus status);
    void onBurstFinished(int exitCode, QProcess::ExitStatus status);
    void onIndexFinished(int exitCode, QProcess::ExitStatus status);
    void ingestTick();
#ifdef WC_HAVE_LIBAV
    void onAvFrame(int frame, const QImage& raw);
    void onAvFailed(const QString& message);
#endif

private:
    void startDecode(int frame);
    void scheduleBurst(int centerFrame);
    void startBurst(int centerFrame);
    void startSequentialIndex();
    QString buildVf(double t) const;
    QString diskPath(const QString& vf, int frame) const;
    QString seqPath(int frame) const;
    bool loadFromDisk(const QString& vf, int frame, QImage& out) const;
    bool loadSeq(int frame, QImage& out) const;
    void saveToDisk(const QString& vf, int frame, const QImage& img) const;

    QString ffmpegPath_ = QStringLiteral("ffmpeg");
    QString sourcePath_;
    VideoInfo info_;
    QTemporaryDir* tempDir_ = nullptr;
    QString tempRoot_;
    QString cacheRoot_;
    QString seqDir_;
    QString rawVf_;              // scale-only chain (for the unfiltered pre-index)
    FrameCache* cache_ = nullptr;

    QProcess* proc_ = nullptr;
    QProcess* burstProc_ = nullptr;
    QProcess* indexProc_ = nullptr;
#ifdef WC_HAVE_LIBAV
    AvDecoderThread* av_ = nullptr;
#endif
    std::function<QImage(const QImage&, double)> transform_;
    QTimer* burstTimer_ = nullptr;
    QTimer* ingestTimer_ = nullptr;

    QString burstDir_;
    bool busy_ = false;
    int currentFrame_ = -1;
    int pendingFrame_ = -1;
    int burstCenter_ = 0;
    int burstStart_ = 0;
    int burstCount_ = 0;
    int expansion_ = 1;
    bool burstRunning_ = false;
    bool seqIndexing_ = false;
    QString currentVf_;
    QString burstVf_;

    // Chunked ingest of a finished burst (keeps the UI responsive).
    bool ingestActive_ = false;
    bool burstDone_ = false;
    int ingestStart_ = 0;
    int ingestNext_ = 0;
    int ingestCount_ = 0;
    QString ingestVf_;

    std::function<QString(double)> filterProvider_;
};

} // namespace wc
