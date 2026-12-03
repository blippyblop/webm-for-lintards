// Qt-free unit tests for the WebMConverter-Qt core. Build & run with
//   scripts/build_core_tests.sh    (uses any C++17 compiler; zig works with no root)
#include "../src/core/commandbuilder.h"
#include "../src/core/easing.h"
#include "../src/core/progressparser.h"
#include "../src/core/previewfilter.h"
#include "../src/core/sizecalc.h"
#include "../src/core/videoinfo.h"

#include <cstdio>
#include <cmath>
#include <string>
#include <vector>

using namespace wc;

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(cond)) {                                                       \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);      \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

#define CHECK_NEAR(a, b, eps) CHECK(std::fabs((a) - (b)) <= (eps))

static bool hasToken(const std::vector<std::string>& v, const std::string& s) {
    for (const auto& t : v) if (t == s) return true;
    return false;
}
static int countCharInArgs(const std::vector<std::string>& v, char c) {
    int n = 0;
    for (const auto& t : v) for (char x : t) if (x == c) ++n;
    return n;
}
static bool hasSubstr(const std::vector<std::string>& v, const std::string& s) {
    for (const auto& t : v) if (t.find(s) != std::string::npos) return true;
    return false;
}
static std::string argAfter(const std::vector<std::string>& v, const std::string& key) {
    for (size_t i = 0; i + 1 < v.size(); ++i)
        if (v[i] == key) return v[i + 1];
    return "";
}

static VideoInfo sampleInfo() {
    VideoInfo i;
    i.path = "/tmp/in.mp4";
    i.durationSeconds = 60.0;
    i.frameRate = Rational{30, 1};
    i.width = 1920;
    i.height = 1080;
    i.pixelFormat = "yuv420p";
    i.hasAudio = true;
    StreamInfo v; v.codecType = "video"; v.codecName = "h264"; v.width = 1920; v.height = 1080;
    StreamInfo a; a.codecType = "audio"; a.codecName = "aac"; a.channels = 2;
    i.streams = {v, a};
    return i;
}

static void testVideoInfoMath() {
    VideoInfo i = sampleInfo();
    CHECK(i.frameAt(2.0) == 60);
    CHECK_NEAR(i.timeOfFrame(60), 2.0, 1e-9);
    CHECK(i.frameCount() == 1800);
    CHECK_NEAR(i.frameRateValue(), 30.0, 1e-9);
}

static void testEasing() {
    std::string e = easingExpression("linear", 0.0, 100.0, 10.0);
    CHECK(e.find("100") != std::string::npos);
    CHECK(e.find("t") != std::string::npos);
    // quadIn should reference squared progress
    std::string q = easingExpression("quadIn", 5.0, 20.0, 4.0);
    CHECK(q.find("5") != std::string::npos);
    CHECK(q.find("20") != std::string::npos);
    // degenerate duration must not divide by zero
    std::string z = easingExpression("linear", 0.0, 1.0, 0.0);
    CHECK(!z.empty());
}

static void testSizeCalc() {
    // 8 MiB target over 60s with 128 kbps audio.
    SizePlan p = planForSize(60.0, 8LL * 1024 * 1024, 128);
    CHECK(p.feasible);
    // expected ~968 kbps video
    CHECK(p.videoKbps > 900 && p.videoKbps < 1000);
    CHECK(p.audioKbps == 128);

    SizePlan bad = planForSize(60.0, 100, 128); // 100 bytes is impossible
    CHECK(!bad.feasible);
}

static void testProgressParser() {
    ProgressParser pp;
    pp.setDuration(60.0);
    bool changed = pp.feed("frame=  300 fps=30 q=0.0 size=  1024kB time=00:00:10.00 bitrate= 838.9kbits/s speed=2.0x");
    CHECK(changed);
    CHECK(pp.last().frame == 300);
    CHECK_NEAR(pp.last().timeSeconds, 10.0, 1e-6);
    CHECK_NEAR(pp.last().percent, (10.0 / 60.0) * 100.0, 1e-3);
    CHECK_NEAR(pp.last().speed, 2.0, 1e-6);

    // Non-progress log lines should not change state.
    CHECK(!pp.feed("Input #0, mov,mp4,m4a from '/tmp/in.mp4':"));
}

static FilterModel emptyFilters() { return FilterModel{}; }

static void testBuilderDefaultVp9() {
    VideoInfo info = sampleInfo();
    FilterModel f = emptyFilters();
    EncodingOptions e;                 // WebM / VP9 / variable / crf 30
    e.sizeLimitBytes = 0;              // clear the 4 MB default to exercise CRF
    e.twoPass = false;
    CommandBuilder b(info, f, e);
    auto passes = b.build("/tmp/in.mp4", "/tmp/out.webm");
    CHECK(passes.size() == 1);
    const auto& a = passes[0].args;
    CHECK(argAfter(a, "-c:v") == "libvpx-vp9");
    CHECK(argAfter(a, "-crf") == "30");
    CHECK(hasToken(a, "-pix_fmt"));
    CHECK(argAfter(a, "-pix_fmt") == "yuv420p");
    CHECK(argAfter(a, "-f") == "webm");
    CHECK(hasToken(a, "-map"));
    CHECK(a.back() == "/tmp/out.webm");
}

static void testBuilderConstantSizeLimit() {
    VideoInfo info = sampleInfo();
    FilterModel f = emptyFilters();
    EncodingOptions e;
    e.rateControl = RateControl::Constant;
    e.sizeLimitBytes = 8LL * 1024 * 1024;
    e.twoPass = false;
    CommandBuilder b(info, f, e);
    auto passes = b.build("/tmp/in.mp4", "/tmp/out.webm");
    const auto& a = passes[0].args;
    CHECK(hasToken(a, "-fs"));
    CHECK(argAfter(a, "-fs") == std::to_string(8LL * 1024 * 1024));
    // video bitrate should be the computed one (~968k)
    std::string br = argAfter(a, "-b:v");
    CHECK(!br.empty() && br.back() == 'k');
}

static void testBuilderTrimAndCrop() {
    VideoInfo info = sampleInfo();
    FilterModel f = emptyFilters();
    f.trim = TrimRange{5.0, 15.0};
    f.crop = Crop{true, 10, 20, 640, 480};
    EncodingOptions e;
    e.twoPass = false;
    CommandBuilder b(info, f, e);
    auto passes = b.build("/tmp/in.mp4", "/tmp/out.webm");
    const auto& a = passes[0].args;
    // input seeking
    CHECK(argAfter(a, "-ss") == "5");
    CHECK(argAfter(a, "-t") == "10");
    // crop via filter_complex
    CHECK(hasToken(a, "-filter_complex"));
    CHECK(hasSubstr(a, "crop=640:480:10:20"));
    CHECK(hasToken(a, "[vout]"));
}

static void testBuilderTwoPass() {
    VideoInfo info = sampleInfo();
    FilterModel f = emptyFilters();
    EncodingOptions e;
    e.twoPass = true;
    e.rateControl = RateControl::Constant;
    CommandBuilder b(info, f, e);
    auto passes = b.build("/tmp/in.mp4", "/tmp/out.webm");
    CHECK(passes.size() == 2);
    CHECK(passes[0].isAnalysisPass);
    CHECK(argAfter(passes[0].args, "-pass") == "1");
    CHECK(argAfter(passes[0].args, "-f") == "null");
    CHECK(argAfter(passes[1].args, "-pass") == "2");
}

static void testBuilderMp4H264AudioDisabled() {
    VideoInfo info = sampleInfo();
    FilterModel f = emptyFilters();
    EncodingOptions e;
    e.codec = VideoCodec::H264;
    e.format = OutputFormat::MP4;
    e.disableAudio = true;
    e.twoPass = false;
    CommandBuilder b(info, f, e);
    auto passes = b.build("/tmp/in.mp4", "/tmp/out.mp4");
    const auto& a = passes[0].args;
    CHECK(argAfter(a, "-c:v") == "libx264");
    CHECK(argAfter(a, "-f") == "mp4");
    CHECK(hasToken(a, "-an"));
}

static void testBuilderAlphaAndHdr() {
    VideoInfo info = sampleInfo();
    FilterModel f = emptyFilters();
    {
        EncodingOptions e; e.useAlpha = true; e.twoPass = false;
        CommandBuilder b(info, f, e);
        auto p = b.build("/tmp/in.mp4", "/tmp/out.webm");
        CHECK(argAfter(p[0].args, "-pix_fmt") == "yuva420p");
    }
    {
        EncodingOptions e; e.hdr = true; e.twoPass = false;
        CommandBuilder b(info, f, e);
        auto p = b.build("/tmp/in.mp4", "/tmp/out.webm");
        CHECK(argAfter(p[0].args, "-pix_fmt") == "yuv420p10le");
        CHECK(hasToken(p[0].args, "-color_primaries"));
    }
}

static void testBuilderResizeRotateRate() {
    VideoInfo info = sampleInfo();
    FilterModel f = emptyFilters();
    f.resizeEnabled = true; f.resizeW = 1280; f.resizeH = 720; f.resizeAlgo = "lanczos";
    f.rotateDegrees = 90;
    EncodingOptions e;
    e.twoPass = false;
    CommandBuilder b(info, f, e);
    auto p = b.build("/tmp/in.mp4", "/tmp/out.webm");
    const auto& a = p[0].args;
    CHECK(hasSubstr(a, "scale=1280:720:flags=lanczos"));
    CHECK(hasSubstr(a, "transpose=1"));
    CHECK(argAfter(a, "-r").empty());   // Rate is a speed change, not an fps flag
}

// The original "Rate" filter is a playback speed multiplier (see
// Filters/Rate.cs: settb=1/9000,setpts=(PTS-STARTPTS)/Multiplier). Regression
// guard for the bug where 400% left a 114 s clip at 114 s / 1 MB instead of
// producing a ~28.5 s clip that still hit the 4 MB size target.
static void testRateFilterIsSpeed() {
    VideoInfo info = sampleInfo();   // 60 s
    {
        FilterModel f = emptyFilters();
        f.ratePercent = 400;
        EncodingOptions e; e.twoPass = false; e.sizeLimitBytes = 0;
        CommandBuilder b(info, f, e);
        CHECK(b.videoFilterGraph().find("settb=1/9000") != std::string::npos);
        CHECK(b.videoFilterGraph().find("setpts='(PTS-STARTPTS)/4'") != std::string::npos);
        CHECK_NEAR(b.outputDuration(), 15.0, 1e-9);

        auto p = b.build("/tmp/in.mp4", "/tmp/out.webm");
        CHECK(hasToken(p[0].args, "-filter_complex"));
        CHECK(argAfter(p[0].args, "-r").empty());
    }
    {
        // Half speed doubles both duration and audio, and must not be clipped
        // by the output-side -t of a trim.
        FilterModel f = emptyFilters();
        f.ratePercent = 50;
        f.trim = TrimRange{10.0, 30.0};
        EncodingOptions e; e.twoPass = false; e.sizeLimitBytes = 0;
        e.disableAudio = false;
        CommandBuilder b(info, f, e);
        CHECK_NEAR(b.outputDuration(), 40.0, 1e-9);   // 20 s / 0.5
        auto p = b.build("/tmp/in.mp4", "/tmp/out.webm");
        CHECK(argAfter(p[0].args, "-ss") == "10");
        CHECK(argAfter(p[0].args, "-t") == "40");     // scaled, not 20
        CHECK(hasSubstr(p[0].args, "atempo=0.5"));
    }
    {
        // 4x audio speed must be chained (atempo tops out at 2.0 per instance).
        FilterModel f = emptyFilters();
        f.ratePercent = 400;
        EncodingOptions e; e.twoPass = false; e.sizeLimitBytes = 0;
        e.disableAudio = false;
        CommandBuilder b(info, f, e);
        const std::string af = b.audioFilterArgs();
        int n = 0;
        for (size_t pos = 0; (pos = af.find("atempo=", pos)) != std::string::npos; ++pos) ++n;
        CHECK(n == 2);
    }
    {
        // Size targeting must be derived from output (sped-up) duration.
        FilterModel slow = emptyFilters();
        FilterModel fast = emptyFilters();
        fast.ratePercent = 400;
        EncodingOptions e; e.twoPass = false;   // default 4 MB cap
        CommandBuilder bs(info, slow, e);
        CommandBuilder bf(info, fast, e);
        CHECK(bf.effectiveVideoKbps() > bs.effectiveVideoKbps());
        CHECK_NEAR(static_cast<double>(bf.effectiveVideoKbps()) /
                   static_cast<double>(bs.effectiveVideoKbps()), 4.0, 0.05);
    }
    {
        // 100% must not emit any rate filters at all.
        FilterModel f = emptyFilters();
        f.ratePercent = 100;
        EncodingOptions e; e.twoPass = false; e.sizeLimitBytes = 0;
        CommandBuilder b(info, f, e);
        CHECK(b.videoFilterGraph().empty());
        CHECK_NEAR(b.outputDuration(), 60.0, 1e-9);
    }
}

static void testBuilderDynamicCrop() {
    VideoInfo info = sampleInfo();
    FilterModel f = emptyFilters();
    f.dynamicCrop.enabled = true;
    f.dynamicCrop.w = 640; f.dynamicCrop.h = 480;
    f.dynamicCrop.keyframes = {
        KeyframeCrop{0.0, 0, 0, 640, 480},
        KeyframeCrop{10.0, 800, 300, 640, 480},
    };
    EncodingOptions e;
    e.twoPass = false;
    CommandBuilder b(info, f, e);
    auto p = b.build("/tmp/in.mp4", "/tmp/out.webm");
    CHECK(hasSubstr(p[0].args, "crop=640:480:x='"));
    CHECK(hasSubstr(p[0].args, "if(lte(t,"));
}

static void testEncodingDefaultsAndAudioMap() {
    VideoInfo info = sampleInfo();
    FilterModel f = emptyFilters();
    EncodingOptions e;   // application defaults: WebM/VP9/CRF, 4 MB cap, audio off
    CHECK(e.format == OutputFormat::WebM);
    CHECK(e.codec == VideoCodec::VP9);
    CHECK(e.rateControl == RateControl::Variable);
    CHECK(e.sizeLimitBytes == 4LL * 1024 * 1024);
    CHECK(e.disableAudio == true);
    CHECK(e.threads == 0);
    CHECK(e.targetFps == 0);
    CHECK(e.twoPass == true);   // two-pass is on by default

    CommandBuilder b(info, f, e);
    auto p = b.build("/tmp/in.mp4", "/tmp/out.webm");
    CHECK(hasToken(p[0].args, "-an"));
    CHECK(hasToken(p[0].args, "-fs"));   // size cap active

    // Audio stream selection.
    EncodingOptions e2;
    e2.disableAudio = false;
    e2.audioStreamIndex = 1;
    e2.twoPass = false;
    CommandBuilder b2(info, f, e2);
    auto p2 = b2.build("/tmp/in.mp4", "/tmp/out.webm");
    CHECK(hasSubstr(p2[0].args, "0:a:1?"));
}

static void testOutputDurationWithTrim() {
    VideoInfo info = sampleInfo();   // 60 s
    FilterModel f = emptyFilters();
    f.trim = TrimRange{5.0, 15.0};
    EncodingOptions e;
    CommandBuilder b(info, f, e);
    CHECK_NEAR(b.outputDuration(), 10.0, 1e-9);
}

static void testPreviewFilter() {
    VideoInfo info = sampleInfo();
    FilterModel f = emptyFilters();
    CHECK(buildPreviewVideoFilter(f, info, 0.0).empty());

    f.crop = Crop{true, 10, 20, 640, 480};
    CHECK(buildPreviewVideoFilter(f, info, 0.0).find("crop=640:480:10:20") != std::string::npos);

    FilterModel g = emptyFilters();
    g.resizeEnabled = true; g.resizeW = 1280; g.resizeH = 720; g.resizeAlgo = "lanczos";
    CHECK(buildPreviewVideoFilter(g, info, 0.0).find("scale=1280:720:flags=lanczos") != std::string::npos);
}

static void testDynamicRateExpression() {
    VideoInfo info = sampleInfo();
    FilterModel f = emptyFilters();
    f.dynamicRateEnabled = true;
    f.dynamicRate = {KeyframeRate{5.0, 1.0}, KeyframeRate{10.0, 0.5}, KeyframeRate{15.0, 1.0}};
    f.trim = TrimRange{5.0, 20.0};   // keyframes shifted by clip start
    f.dynamicRateSmoothing = false;
    EncodingOptions e; e.twoPass = false; e.sizeLimitBytes = 0;
    CommandBuilder b(info, f, e);
    auto p = b.build("/tmp/in.mp4", "/tmp/out.webm");
    bool hasSetpts = false;
    for (const auto& t : p[0].args) if (t.find("setpts=") != std::string::npos) hasSetpts = true;
    CHECK(hasSetpts);
    CHECK(hasSubstr(p[0].args, "STARTPTS"));
    CHECK(hasSubstr(p[0].args, "lte(T,"));          // correct setpts variable
    CHECK(!hasSubstr(p[0].args, "lte(t,"));         // old invalid variable gone

    // Smoothing should emit a blend expression too.
    f.dynamicRateSmoothing = true;
    f.dynamicRateSmoothingOverlap = 1.0;
    CommandBuilder b2(info, f, e);
    auto p2 = b2.build("/tmp/in.mp4", "/tmp/out.webm");
    CHECK(hasSubstr(p2[0].args, "lte(T,"));
}

static void testFilterInjectionSanitised() {
    VideoInfo info = sampleInfo();
    FilterModel f = emptyFilters();

    f.resizeEnabled = true; f.resizeW = 100; f.resizeH = 100;
    f.resizeAlgo = "lanczos,drawtext=text=pwn";
    f.caption.enabled = true;
    f.caption.text = "a'b'c";                 // quote breakout attempt
    f.caption.color = "red:x=1";              // option injection attempt
    f.caption.borderColor = "black,";
    f.subtitle.enabled = true;
    f.subtitle.path = "/tmp/s.srt':movie=/tmp/pwn";
    f.overlay.enabled = true;
    f.overlay.imagePath = "/tmp/o.png':drawtext=text=pwn";

    EncodingOptions e; e.twoPass = false; e.sizeLimitBytes = 0;
    CommandBuilder b(info, f, e);
    auto p = b.build("/tmp/in.mp4", "/tmp/out.webm");
    const auto& a = p[0].args;

    CHECK(hasSubstr(a, "flags=bicubic"));        // invalid algo -> bicubic
    CHECK(hasSubstr(a, "fontcolor=white"));      // invalid colour -> white
    CHECK(hasSubstr(a, "bordercolor=black"));
    CHECK(countCharInArgs(a, '\'') == 2);        // only our text quotes; no breakout
    CHECK(!hasSubstr(a, "subtitles="));          // unsafe path dropped
    CHECK(!hasSubstr(a, "movie="));              // unsafe overlay path dropped

    // Safe variants are still kept.
    FilterModel g = emptyFilters();
    g.subtitle.enabled = true;
    g.subtitle.path = "/tmp/ok.srt";
    FilterModel h = emptyFilters();
    h.resizeEnabled = true; h.resizeW = 100; h.resizeH = 100; h.resizeAlgo = "lanczos";
    h.eq.enabled = true; h.eq.gamma = 1.2;
    CommandBuilder b2(info, g, e);
    CHECK(hasSubstr(b2.build("/tmp/in.mp4", "/tmp/out.webm")[0].args, "subtitles="));
    CommandBuilder b3(info, h, e);
    CHECK(hasSubstr(b3.build("/tmp/in.mp4", "/tmp/out.webm")[0].args, "flags=lanczos"));
}

static void testBuilderStabilization() {
    VideoInfo info = sampleInfo();
    FilterModel f = emptyFilters();
    f.stabilization.enabled = true;
    f.stabilization.shakiness = 5;
    f.stabilization.accuracy = 15;
    EncodingOptions e;
    e.twoPass = false;
    CommandBuilder b(info, f, e);
    auto p = b.build("/tmp/in.mp4", "/tmp/out.webm");
    CHECK(p.size() == 2);                       // detect pass + encode pass
    CHECK(p[0].isAnalysisPass);
    CHECK(hasSubstr(p[0].args, "vidstabdetect="));
    CHECK(hasSubstr(p[1].args, "vidstabtransform=input=.webmforlintards_transforms.trf"));
}

static void testBuilderGrid() {
    VideoInfo info = sampleInfo();
    FilterModel f = emptyFilters();
    f.grid.enabled = true;
    f.grid.otherFile = "/tmp/two.mp4";
    f.grid.vertical = false;
    EncodingOptions e;
    CommandBuilder b(info, f, e);
    auto p = b.build("/tmp/one.mp4", "/tmp/out.webm");
    const auto& a = p[0].args;
    CHECK(hasToken(a, "hstack"));
    CHECK(hasSubstr(a, "/tmp/two.mp4"));
}

int main() {
    testVideoInfoMath();
    testEasing();
    testSizeCalc();
    testProgressParser();
    testBuilderDefaultVp9();
    testBuilderConstantSizeLimit();
    testBuilderTrimAndCrop();
    testBuilderTwoPass();
    testBuilderMp4H264AudioDisabled();
    testBuilderAlphaAndHdr();
    testBuilderResizeRotateRate();
    testRateFilterIsSpeed();
    testBuilderDynamicCrop();
    testEncodingDefaultsAndAudioMap();
    testOutputDurationWithTrim();
    testPreviewFilter();
    testDynamicRateExpression();
    testFilterInjectionSanitised();
    testBuilderStabilization();
    testBuilderGrid();

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
