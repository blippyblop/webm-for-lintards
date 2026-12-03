#pragma once

#include <QDialog>

#include "core/filtermodel.h"
#include "core/videoinfo.h"

class QDoubleSpinBox;
class QLabel;
class QSlider;
class QSpinBox;

namespace wc {

// Edits FilterModel::ratePercent. Like the original RateForm this is a
// playback *speed* multiplier: 400% plays four times faster and produces a
// quarter-length clip. 100% means "no rate filter".
class RateDialog : public QDialog {
    Q_OBJECT
public:
    explicit RateDialog(FilterModel& model, const VideoInfo& info, QWidget* parent = nullptr);

    void accept() override;

private:
    void syncFromPercent(int percent);
    void syncFromFps(double fps);
    void updatePreview();

    FilterModel& model_;
    const VideoInfo& info_;

    QSpinBox* percentSpin_ = nullptr;
    QSlider* percentSlider_ = nullptr;
    QDoubleSpinBox* fpsSpin_ = nullptr;
    QLabel* originalLabel_ = nullptr;
    QLabel* scaledLabel_ = nullptr;
};

} // namespace wc
