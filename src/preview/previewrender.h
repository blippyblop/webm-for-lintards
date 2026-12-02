#pragma once
// Applies the visual filters to a decoded raw frame for popup/main previews.
// (Approximation of the ffmpeg graph, but fast enough to run per frame.)

#include <QImage>

#include "core/filtermodel.h"
#include "core/videoinfo.h"

namespace wc {

QImage renderPreviewFrame(const QImage& raw, const FilterModel& filters,
                          const VideoInfo& info, double tSeconds);

} // namespace wc
