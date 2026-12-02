#include "preview/previewrender.h"

#include <QPainter>
#include <QColor>
#include <QFont>
#include <QHash>
#include <QTransform>

#include <algorithm>
#include <cmath>

namespace wc {

namespace {

double evalKf(const std::vector<std::pair<double, double>>& pts, double t) {
    if (pts.empty()) return 0.0;
    if (pts.size() == 1 || t <= pts.front().first) return pts.front().second;
    if (t >= pts.back().first) return pts.back().second;
    for (size_t i = 0; i + 1 < pts.size(); ++i) {
        if (t >= pts[i].first && t <= pts[i + 1].first) {
            const double span = pts[i + 1].first - pts[i].first;
            const double f = span > 0 ? (t - pts[i].first) / span : 0.0;
            return pts[i].second + (pts[i + 1].second - pts[i].second) * f;
        }
    }
    return pts.back().second;
}

bool inRange(double start, double end, double t) {
    if (start <= 0.0 && end <= 0.0) return true;
    return t >= start && t <= end;
}

void applyEq(QImage& img, double gamma, double saturation, double contrast) {
    if (img.format() != QImage::Format_RGB888) img = img.convertToFormat(QImage::Format_RGB888);
    unsigned char lut[256];
    for (int i = 0; i < 256; ++i) {
        double v = i / 255.0;
        v = std::pow(v, 1.0 / std::max(0.01, gamma));
        v = (v - 0.5) * contrast + 0.5;
        v = std::clamp(v, 0.0, 1.0);
        lut[i] = static_cast<unsigned char>(std::lround(v * 255.0));
    }
    for (int y = 0; y < img.height(); ++y) {
        unsigned char* p = img.scanLine(y);
        for (int x = 0; x < img.width(); ++x, p += 3) {
            const double r = lut[p[0]];
            const double g = lut[p[1]];
            const double b = lut[p[2]];
            const double luma = 0.299 * r + 0.587 * g + 0.114 * b;
            p[0] = static_cast<unsigned char>(std::clamp(luma + (r - luma) * saturation, 0.0, 255.0));
            p[1] = static_cast<unsigned char>(std::clamp(luma + (g - luma) * saturation, 0.0, 255.0));
            p[2] = static_cast<unsigned char>(std::clamp(luma + (b - luma) * saturation, 0.0, 255.0));
        }
    }
}

QImage overlayImage(const QString& path) {
    static QHash<QString, QImage> cache;
    auto it = cache.find(path);
    if (it != cache.end()) return it.value();
    QImage img(path);
    cache.insert(path, img);
    return img;
}

} // namespace

QImage renderPreviewFrame(const QImage& raw, const FilterModel& f, const VideoInfo& info, double t) {
    if (raw.isNull()) return raw;
    QImage img = raw;

    const double sx = (info.width > 0) ? static_cast<double>(img.width()) / info.width : 1.0;
    const double sy = (info.height > 0) ? static_cast<double>(img.height()) / info.height : 1.0;

    // Denoise (approx): downscale + upscale.
    if (f.denoise) {
        const int div = std::max(2, 8 - 2 * std::clamp(f.denoiseStrength, 0, 2));
        img = img.scaled(std::max(1, img.width() / div), std::max(1, img.height() / div),
                         Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                  .scaled(raw.size(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }

    // Crop / dynamic crop.
    int cx = 0, cy = 0, cw = 0, ch = 0;
    bool doCrop = false;
    if (f.crop.enabled && f.crop.w > 0 && f.crop.h > 0) {
        cx = f.crop.x; cy = f.crop.y; cw = f.crop.w; ch = f.crop.h; doCrop = true;
    } else if (f.dynamicCrop.enabled && f.dynamicCrop.keyframes.size() >= 2) {
        std::vector<std::pair<double, double>> xs, ys;
        for (const auto& k : f.dynamicCrop.keyframes) {
            xs.emplace_back(k.time, static_cast<double>(k.x));
            ys.emplace_back(k.time, static_cast<double>(k.y));
        }
        cw = f.dynamicCrop.w > 0 ? f.dynamicCrop.w : f.dynamicCrop.keyframes.front().w;
        ch = f.dynamicCrop.h > 0 ? f.dynamicCrop.h : f.dynamicCrop.keyframes.front().h;
        cx = static_cast<int>(std::lround(evalKf(xs, t)));
        cy = static_cast<int>(std::lround(evalKf(ys, t)));
        doCrop = cw > 0 && ch > 0;
    }
    if (doCrop) {
        QRect r(static_cast<int>(std::lround(cx * sx)), static_cast<int>(std::lround(cy * sy)),
                static_cast<int>(std::lround(cw * sx)), static_cast<int>(std::lround(ch * sy)));
        r = r.intersected(img.rect());
        if (r.width() >= 2 && r.height() >= 2) img = img.copy(r);
    }

    // Resize.
    if (f.resizeEnabled && f.resizeW > 0 && f.resizeH > 0) {
        int w = f.resizeW, h = f.resizeH;
        const int longest = std::max(w, h);
        if (longest > 960) {
            const double k = 960.0 / longest;
            w = std::max(2, static_cast<int>(std::lround(w * k)));
            h = std::max(2, static_cast<int>(std::lround(h * k)));
        }
        img = img.scaled(w, h, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }

    // Rotate.
    if (f.rotateDegrees % 360 != 0) {
        QTransform tr;
        tr.rotate(f.rotateDegrees % 360);
        img = img.transformed(tr, Qt::SmoothTransformation);
    }

    // Colour.
    if (f.eq.enabled)
        applyEq(img, f.eq.gamma, f.eq.saturation, f.eq.contrast);

    // Caption + overlay + fade need painting.
    const bool wantCaption = f.caption.enabled && !f.caption.text.empty() &&
                             inRange(f.caption.start, f.caption.end, t);
    const bool wantOverlay = f.overlay.enabled && !f.overlay.imagePath.empty() &&
                             inRange(f.overlay.start, f.overlay.end, t);
    const double dur = info.durationSeconds;
    double fadeFactor = 1.0;
    if (f.fade.enabled) {
        if (f.fade.inDuration > 0 && t < f.fade.inDuration) fadeFactor = std::min(fadeFactor, t / f.fade.inDuration);
        if (f.fade.outDuration > 0 && dur > 0 && t > dur - f.fade.outDuration)
            fadeFactor = std::min(fadeFactor, std::max(0.0, (dur - t) / f.fade.outDuration));
    }
    const bool wantFade = f.fade.enabled && fadeFactor < 1.0;

    if (wantCaption || wantOverlay || wantFade) {
        if (img.format() != QImage::Format_ARGB32)
            img = img.convertToFormat(QImage::Format_ARGB32);
        QPainter p(&img);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setRenderHint(QPainter::TextAntialiasing, true);

        if (wantOverlay) {
            QImage ov = overlayImage(QString::fromStdString(f.overlay.imagePath));
            if (!ov.isNull()) {
                const int ox = static_cast<int>(std::lround(f.overlay.x * sx));
                const int oy = static_cast<int>(std::lround(f.overlay.y * sy));
                const int ow = std::max(1, static_cast<int>(std::lround(ov.width() * sx)));
                const int oh = std::max(1, static_cast<int>(std::lround(ov.height() * sy)));
                p.drawImage(QRect(ox, oy, ow, oh), ov);
            }
        }

        if (wantCaption) {
            QFont font(QString::fromStdString(f.caption.fontFamily));
            font.setPixelSize(std::max(1, static_cast<int>(std::lround(f.caption.fontSize * sy))));
            p.setFont(font);
            const QString text = QString::fromStdString(f.caption.text);
            const int x = static_cast<int>(std::lround(f.caption.x * sx));
            const int y = static_cast<int>(std::lround(f.caption.y * sy));
            p.setPen(QColor(QString::fromStdString(f.caption.borderColor)));
            for (const QPoint& d : {QPoint(-2, 0), QPoint(2, 0), QPoint(0, -2), QPoint(0, 2)})
                p.drawText(QPoint(x + d.x(), y + d.y()), text);
            p.setPen(QColor(QString::fromStdString(f.caption.color)));
            p.drawText(QPoint(x, y), text);
        }

        if (wantFade) {
            p.fillRect(img.rect(), QColor(0, 0, 0, static_cast<int>(std::lround((1.0 - fadeFactor) * 255.0))));
        }
        p.end();
    }

    return img;
}

} // namespace wc
