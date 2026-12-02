#pragma once
// In-process video decoder (libavformat/libavcodec/libswscale). Keeps the file
// open on a worker thread, seeks by keyframe and decodes forward while
// cancelling quickly when a newer scrub request arrives. This removes the
// per-seek process spawn that made scrubbing slow.

#include <QImage>
#include <QString>
#include <QThread>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>

#include "core/videoinfo.h"

struct AVFormatContext;
struct AVCodecContext;
struct SwsContext;
struct AVFrame;

namespace wc {

class AvDecoderThread : public QThread {
    Q_OBJECT
public:
    AvDecoderThread(QString path, VideoInfo info, QObject* parent = nullptr);
    ~AvDecoderThread() override;

    void requestFrame(int frame);
    void stopDecoder();

signals:
    void frameReady(int frame, const QImage& image);
    void failed(const QString& message);

protected:
    void run() override;

private:
    bool openInput();
    void closeInput();
    bool decodeTo(int targetFrame, QImage& out, bool& superseded);
    QImage toQImage(AVFrame* frame);
    int64_t ptsForFrame(int frame) const;

    QString path_;
    VideoInfo info_;
    std::atomic<bool> running_{true};
    std::atomic<int> pending_{-1};
    std::mutex mutex_;
    std::condition_variable cv_;

    AVFormatContext* fmt_ = nullptr;
    AVCodecContext* dec_ = nullptr;
    SwsContext* sws_ = nullptr;
    int stream_ = -1;
    int64_t tbNum_ = 1;
    int64_t tbDen_ = 1;
    double fps_ = 30.0;
    int lastTargetFrame_ = -1;
};

} // namespace wc
