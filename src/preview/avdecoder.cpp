#include "preview/avdecoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>

namespace wc {

AvDecoderThread::AvDecoderThread(QString path, VideoInfo info, QObject* parent)
    : QThread(parent), path_(std::move(path)), info_(info) {}

AvDecoderThread::~AvDecoderThread() {
    stopDecoder();
    wait();
}

void AvDecoderThread::requestFrame(int frame) {
    pending_.store(frame);
    cv_.notify_one();
}

void AvDecoderThread::stopDecoder() {
    running_.store(false);
    pending_.store(-1);
    cv_.notify_all();
}

bool AvDecoderThread::openInput() {
    const QByteArray utf8 = path_.toUtf8();
    if (avformat_open_input(&fmt_, utf8.constData(), nullptr, nullptr) < 0) return false;
    if (avformat_find_stream_info(fmt_, nullptr) < 0) return false;

    stream_ = av_find_best_stream(fmt_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (stream_ < 0) return false;

    AVStream* st = fmt_->streams[stream_];
    const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec) return false;

    dec_ = avcodec_alloc_context3(codec);
    if (!dec_) return false;
    if (avcodec_parameters_to_context(dec_, st->codecpar) < 0) return false;
    dec_->thread_count = 2;
    if (avcodec_open2(dec_, codec, nullptr) < 0) return false;

    tbNum_ = st->time_base.num;
    tbDen_ = st->time_base.den > 0 ? st->time_base.den : 1;

    AVRational fr = st->avg_frame_rate;
    if (fr.num <= 0 || fr.den <= 0) fr = st->r_frame_rate;
    fps_ = (fr.num > 0 && fr.den > 0) ? static_cast<double>(fr.num) / fr.den : info_.frameRateValue();
    if (fps_ <= 0.0) fps_ = 30.0;

    return true;
}

void AvDecoderThread::closeInput() {
    if (sws_) { sws_freeContext(sws_); sws_ = nullptr; }
    if (dec_) { avcodec_free_context(&dec_); dec_ = nullptr; }
    if (fmt_) { avformat_close_input(&fmt_); fmt_ = nullptr; }
    stream_ = -1;
}

int64_t AvDecoderThread::ptsForFrame(int frame) const {
    const double tbSec = static_cast<double>(tbNum_) / tbDen_;
    if (tbSec <= 0.0) return 0;
    const double sec = frame / fps_;
    return static_cast<int64_t>(std::llround(sec / tbSec));
}

QImage AvDecoderThread::toQImage(AVFrame* frame) {
    if (!frame || frame->width <= 0 || frame->height <= 0) return QImage();

    int dstW = std::min(960, frame->width);
    if (dstW % 2) --dstW;
    if (dstW < 2) dstW = frame->width;
    int dstH = static_cast<int>(std::lround(static_cast<double>(frame->height) * dstW / frame->width));
    if (dstH % 2) --dstH;
    if (dstH < 2) dstH = frame->height;

    sws_ = sws_getCachedContext(sws_, frame->width, frame->height,
                                static_cast<AVPixelFormat>(frame->format), dstW, dstH,
                                AV_PIX_FMT_RGB24, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws_) return QImage();

    QImage out(dstW, dstH, QImage::Format_RGB888);
    uint8_t* dstData[4] = {out.bits(), nullptr, nullptr, nullptr};
    int dstLines[4] = {static_cast<int>(out.bytesPerLine()), 0, 0, 0};
    sws_scale(sws_, frame->data, frame->linesize, 0, frame->height, dstData, dstLines);
    return out;
}

bool AvDecoderThread::decodeTo(int targetFrame, QImage& out, bool& superseded) {
    superseded = false;
    if (!fmt_ || !dec_ || stream_ < 0) return false;

    const bool canContinue = lastTargetFrame_ >= 0 && targetFrame >= lastTargetFrame_ &&
                             (targetFrame - lastTargetFrame_) <= 300;
    if (!canContinue) {
        const int64_t targetPts = ptsForFrame(targetFrame);
        if (av_seek_frame(fmt_, stream_, targetPts, AVSEEK_FLAG_BACKWARD) < 0)
            av_seek_frame(fmt_, stream_, 0, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(dec_);
    }

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    if (!pkt || !frame) {
        if (pkt) av_packet_free(&pkt);
        if (frame) av_frame_free(&frame);
        return false;
    }

    const double targetSec = targetFrame / fps_;
    const double tbSec = static_cast<double>(tbNum_) / tbDen_;
    bool found = false;

    auto consider = [&](AVFrame* fr) -> bool {
        if (!running_.load()) return true;
        if (pending_.load() >= 0) { superseded = true; return true; }  // newer seek wins
        const int64_t ts = fr->pts;   // stable across FFmpeg 4–7
        if (ts != AV_NOPTS_VALUE) {
            const double sec = ts * tbSec;
            if (sec + 1.0 / (fps_ * 2.0) >= targetSec) {
                out = toQImage(fr);
                found = !out.isNull();
                return true;
            }
        }
        return false;
    };

    while (running_.load() && !found && !superseded) {
        const int ret = av_read_frame(fmt_, pkt);
        if (ret < 0) {
            avcodec_send_packet(dec_, nullptr);   // flush
            while (true) {
                const int r = avcodec_receive_frame(dec_, frame);
                if (r == AVERROR(EAGAIN) || r == AVERROR_EOF || r < 0) break;
                const bool done = consider(frame);
                av_frame_unref(frame);
                if (done) break;
            }
            break;
        }

        if (pkt->stream_index != stream_) {
            av_packet_unref(pkt);
            continue;
        }
        const int r = avcodec_send_packet(dec_, pkt);
        av_packet_unref(pkt);
        if (r < 0 && r != AVERROR(EAGAIN)) continue;

        while (true) {
            const int rr = avcodec_receive_frame(dec_, frame);
            if (rr == AVERROR(EAGAIN) || rr == AVERROR_EOF || rr < 0) break;
            const bool done = consider(frame);
            av_frame_unref(frame);
            if (done) break;
        }
    }

    av_frame_free(&frame);
    av_packet_free(&pkt);
    if (found) lastTargetFrame_ = targetFrame;
    return found;
}

void AvDecoderThread::run() {
    if (!openInput()) {
        emit failed(tr("In-process decoder could not open the file"));
        closeInput();
        return;
    }

    while (running_.load()) {
        int target = -1;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] {
                return !running_.load() || pending_.load() >= 0;
            });
            if (!running_.load()) break;
            target = pending_.exchange(-1);
        }
        if (target < 0) continue;

        QImage image;
        bool superseded = false;
        const bool ok = decodeTo(target, image, superseded);
        if (!running_.load()) break;
        if (ok && !superseded && !image.isNull())
            emit frameReady(target, image);
    }

    closeInput();
}

} // namespace wc
