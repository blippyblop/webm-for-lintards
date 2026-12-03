#include "ui/dialogs/ratedialog.h"

#include <algorithm>
#include <cmath>

#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QVBoxLayout>

namespace wc {

namespace {
constexpr int kMinPercent = 5;      // 5% = 20x slower
constexpr int kMaxPercent = 400;    // 400% = 4x faster (original trackbar range)
constexpr int kDefaultPercent = 100;

QString formatDuration(double seconds) {
    if (!(seconds > 0.0) || !std::isfinite(seconds))
        return QStringLiteral("--:--:--");
    const long long total = static_cast<long long>(std::llround(seconds));
    const long long h = total / 3600;
    const long long m = (total % 3600) / 60;
    const long long s = total % 60;
    return QStringLiteral("%1:%2:%3")
        .arg(h, 2, 10, QLatin1Char('0'))
        .arg(m, 2, 10, QLatin1Char('0'))
        .arg(s, 2, 10, QLatin1Char('0'));
}
} // namespace

RateDialog::RateDialog(FilterModel& model, const VideoInfo& info, QWidget* parent)
    : QDialog(parent), model_(model), info_(info) {
    setWindowTitle(tr("Rate"));

    const double sourceFps = info_.frameRateValue();
    const int initialPercent = std::clamp(model_.ratePercent, kMinPercent, kMaxPercent);

    auto* form = new QFormLayout;

    percentSpin_ = new QSpinBox(this);
    percentSpin_->setRange(kMinPercent, kMaxPercent);
    percentSpin_->setSingleStep(5);
    percentSpin_->setSuffix(tr(" %"));
    percentSpin_->setValue(initialPercent);

    percentSlider_ = new QSlider(Qt::Horizontal, this);
    percentSlider_->setRange(kMinPercent, kMaxPercent);
    percentSlider_->setSingleStep(5);
    percentSlider_->setPageStep(25);
    percentSlider_->setValue(initialPercent);

    auto* percentRow = new QHBoxLayout;
    percentRow->addWidget(percentSlider_, 1);
    percentRow->addWidget(percentSpin_);
    form->addRow(tr("Playback speed:"), percentRow);

    fpsSpin_ = new QDoubleSpinBox(this);
    fpsSpin_->setRange(0.1, 240.0);
    fpsSpin_->setDecimals(3);
    fpsSpin_->setSuffix(tr(" fps"));
    fpsSpin_->setEnabled(sourceFps > 0.0);
    if (sourceFps > 0.0) {
        fpsSpin_->setValue(sourceFps * initialPercent / 100.0);
    } else {
        fpsSpin_->setSpecialValueText(tr("unknown"));
    }
    form->addRow(tr("Equivalent rate:"), fpsSpin_);

    auto* preview = new QGroupBox(tr("Duration"), this);
    auto* previewForm = new QFormLayout(preview);
    originalLabel_ = new QLabel(preview);
    scaledLabel_ = new QLabel(preview);
    previewForm->addRow(tr("Original:"), originalLabel_);
    previewForm->addRow(tr("After rate change:"), scaledLabel_);

    auto* note = new QLabel(tr("This changes playback speed (video and audio), not the "
                               "encoded frame rate. 400% makes the clip 4x shorter; "
                               "50% makes it 2x longer."),
                            this);
    note->setWordWrap(true);
    note->setStyleSheet(QStringLiteral("color:#666;"));

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    auto* reset = buttons->addButton(tr("Reset to 100%"), QDialogButtonBox::ResetRole);

    auto* layout = new QVBoxLayout(this);
    layout->addLayout(form);
    layout->addWidget(preview);
    layout->addWidget(note);
    layout->addWidget(buttons);

    connect(percentSlider_, &QSlider::valueChanged, this, [this](int v) {
        QSignalBlocker b(percentSpin_);
        percentSpin_->setValue(v);
        syncFromPercent(v);
    });
    connect(percentSpin_, &QSpinBox::valueChanged, this, [this](int v) {
        QSignalBlocker b(percentSlider_);
        percentSlider_->setValue(v);
        syncFromPercent(v);
    });
    connect(fpsSpin_, &QDoubleSpinBox::valueChanged, this, [this](double v) {
        syncFromFps(v);
    });
    connect(reset, &QPushButton::clicked, this, [this] {
        percentSpin_->setValue(kDefaultPercent);
        percentSlider_->setValue(kDefaultPercent);
        syncFromPercent(kDefaultPercent);
    });
    connect(buttons, &QDialogButtonBox::accepted, this, &RateDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &RateDialog::reject);

    updatePreview();
}

void RateDialog::syncFromPercent(int percent) {
    const double sourceFps = info_.frameRateValue();
    if (sourceFps > 0.0) {
        QSignalBlocker b(fpsSpin_);
        fpsSpin_->setValue(std::clamp(sourceFps * percent / 100.0, 0.1, 240.0));
    }
    updatePreview();
}

void RateDialog::syncFromFps(double fps) {
    const double sourceFps = info_.frameRateValue();
    if (sourceFps <= 0.0)
        return;
    const int percent = std::clamp(static_cast<int>(std::lround(fps / sourceFps * 100.0)),
                                   kMinPercent, kMaxPercent);
    QSignalBlocker b1(percentSpin_);
    QSignalBlocker b2(percentSlider_);
    percentSpin_->setValue(percent);
    percentSlider_->setValue(percent);
    updatePreview();
}

void RateDialog::updatePreview() {
    // The original RateForm previews against the current clip length, so take
    // an active trim into account instead of always using source duration.
    double duration = info_.durationSeconds;
    if (!model_.multiTrim.empty()) {
        double total = 0.0;
        for (const auto& r : model_.multiTrim)
            if (r.end > r.start) total += (r.end - r.start);
        if (total > 0.0) duration = total;
    } else if (model_.trim && model_.trim->end > model_.trim->start) {
        duration = model_.trim->end - model_.trim->start;
    }
    const double speed = std::max(0.01, percentSpin_->value() / 100.0);
    originalLabel_->setText(formatDuration(duration));
    scaledLabel_->setText(formatDuration(duration / speed));
}

void RateDialog::accept() {
    model_.ratePercent = std::clamp(percentSpin_->value(), kMinPercent, kMaxPercent);
    QDialog::accept();
}

} // namespace wc
