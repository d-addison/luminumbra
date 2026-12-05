#include "FrameHealth.h"

#include "core/Log.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>

namespace Luminumbra::Rendering {

namespace {

// Rec. 709 luminance of an sRGB byte triple, normalized to [0,1]. Matches
// FrameScan::LumaOf so the two diagnostics speak the same units.
inline double LumaOf(unsigned char r, unsigned char g, unsigned char b) {
    return (0.2126 * r + 0.7152 * g + 0.0722 * b) / 255.0;
}

// Each analysis buffer and queue is bounded by the validated RGB readback pixel
// count. Floods visit each pixel once; ring expansion has a fixed radius of three.
struct AnalysisImage {
    int width = 0;
    int height = 0;
    std::vector<double> luma;
    std::vector<unsigned char> mask;
};

AnalysisImage Downsample(int width, int height, const std::vector<unsigned char>& rgb) {
    const auto factor = std::max(
        std::size_t{1},
        (static_cast<std::size_t>(height) + FrameHealthThresholds::downsample_rounding_height) /
            FrameHealthThresholds::analysis_reference_height);
    AnalysisImage image;
    image.width = static_cast<int>(static_cast<std::size_t>(width) / factor);
    image.height = static_cast<int>(static_cast<std::size_t>(height) / factor);
    const auto count =
        static_cast<std::size_t>(image.width) * static_cast<std::size_t>(image.height);
    image.luma.resize(count);
    image.mask.resize(count);
    for (int y = 0; y < image.height; ++y) {
        for (int x = 0; x < image.width; ++x) {
            double red = 0.0, green = 0.0, blue = 0.0;
            for (std::size_t dy = 0; dy < factor; ++dy) {
                for (std::size_t dx = 0; dx < factor; ++dx) {
                    const auto source = ((static_cast<std::size_t>(y) * factor + dy) *
                                             static_cast<std::size_t>(width) +
                                         static_cast<std::size_t>(x) * factor + dx) *
                                        3;
                    red += rgb[source];
                    green += rgb[source + 1];
                    blue += rgb[source + 2];
                }
            }
            const double samples = static_cast<double>(factor) * static_cast<double>(factor);
            red /= samples;
            green /= samples;
            blue /= samples;
            const auto pixel = static_cast<std::size_t>(y) * static_cast<std::size_t>(image.width) +
                               static_cast<std::size_t>(x);
            image.luma[pixel] = (0.2126 * red + 0.7152 * green + 0.0722 * blue) / 255.0;
            image.mask[pixel] =
                std::max({red, green, blue}) <= FrameHealthThresholds::edge_black_max_channel ? 1
                                                                                              : 0;
        }
    }
    return image;
}

template<typename Visitor>
void Neighbours(std::size_t pixel, int width, int height, bool diagonal, const Visitor& visit) {
    const int x = static_cast<int>(pixel % static_cast<std::size_t>(width));
    const int y = static_cast<int>(pixel / static_cast<std::size_t>(width));
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            if ((dx == 0 && dy == 0) || (!diagonal && dx != 0 && dy != 0)) {
                continue;
            }
            const int nx = x + dx, ny = y + dy;
            if (nx >= 0 && nx < width && ny >= 0 && ny < height) {
                visit(static_cast<std::size_t>(ny) * static_cast<std::size_t>(width) +
                      static_cast<std::size_t>(nx));
            }
        }
    }
}

void FindEdgeBlack(AnalysisImage& image, FrameDefectMetrics& metrics) {
    std::vector<std::size_t> queue;
    const auto count = image.luma.size();
    for (std::size_t seed = 0; seed < count; ++seed) {
        const auto x = seed % static_cast<std::size_t>(image.width);
        const auto y = seed / static_cast<std::size_t>(image.width);
        if ((x != 0 && x + 1 != static_cast<std::size_t>(image.width) && y != 0 &&
             y + 1 != static_cast<std::size_t>(image.height)) ||
            image.mask[seed] != 1) {
            continue;
        }
        queue.clear();
        queue.push_back(seed);
        image.mask[seed] = 3; // black, visited
        EdgeBlackMetrics component;
        component.x0 = component.x1 = static_cast<int>(x);
        component.y0 = component.y1 = static_cast<int>(y);
        for (std::size_t head = 0; head < queue.size(); ++head) {
            const auto pixel = queue[head];
            const int px = static_cast<int>(pixel % static_cast<std::size_t>(image.width));
            const int py = static_cast<int>(pixel / static_cast<std::size_t>(image.width));
            component.x0 = std::min(component.x0, px);
            component.x1 = std::max(component.x1, px);
            component.y0 = std::min(component.y0, py);
            component.y1 = std::max(component.y1, py);
            Neighbours(pixel, image.width, image.height, false, [&](std::size_t next) {
                if (image.mask[next] == 1) {
                    image.mask[next] = 3;
                    queue.push_back(next);
                }
            });
        }
        component.pixels = queue.size();
        component.fraction = static_cast<double>(component.pixels) / static_cast<double>(count);
        if (component.fraction < FrameHealthThresholds::edge_black_min_fraction ||
            component.fraction > FrameHealthThresholds::edge_black_max_fraction) {
            continue;
        }
        const auto component_count = queue.size();
        for (const auto pixel : queue) {
            image.mask[pixel] |= 4; // temporary dilation membership
        }
        std::size_t begin = 0;
        double ring_sum = 0.0;
        for (int step = 0; step < 3; ++step) {
            const auto end = queue.size();
            for (auto head = begin; head < end; ++head) {
                Neighbours(queue[head], image.width, image.height, false, [&](std::size_t next) {
                    if ((image.mask[next] & 4) == 0) {
                        image.mask[next] |= 4;
                        queue.push_back(next);
                        ring_sum += image.luma[next];
                    }
                });
            }
            begin = end;
        }
        for (const auto pixel : queue) {
            image.mask[pixel] &= static_cast<unsigned char>(~4U);
        }
        const auto ring_count = queue.size() - component_count;
        component.ring_luma = ring_count == 0 ? 0.0 : ring_sum / static_cast<double>(ring_count);
        if (component.ring_luma >= FrameHealthThresholds::edge_black_min_ring_luma &&
            component.pixels > metrics.edge_black.pixels) {
            component.left = component.x0 == 0;
            component.right = component.x1 == image.width - 1;
            component.top = component.y0 == 0;
            component.bottom = component.y1 == image.height - 1;
            metrics.edge_black = component;
        }
    }
}

struct SummedLuma {
    std::size_t stride;
    int width;
    int height;
    std::vector<double> sum;
    std::vector<double> square;

    explicit SummedLuma(const AnalysisImage& image)
        : stride(static_cast<std::size_t>(image.width) + 1)
        , width(image.width)
        , height(image.height)
        , sum(stride * (static_cast<std::size_t>(height) + 1))
        , square(sum.size()) {
        for (int y = 0; y < height; ++y) {
            double row = 0.0, row_square = 0.0;
            for (int x = 0; x < width; ++x) {
                const auto luma =
                    image.luma[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                               static_cast<std::size_t>(x)];
                row += luma;
                row_square += luma * luma;
                const auto index =
                    (static_cast<std::size_t>(y) + 1) * stride + static_cast<std::size_t>(x) + 1;
                sum[index] = sum[index - stride] + row;
                square[index] = square[index - stride] + row_square;
            }
        }
    }

    struct Box {
        double sum;
        double square;
        int count;
    };
    Box box(int x, int y, int radius) const {
        const auto x0 = static_cast<std::size_t>(std::max(0, x - radius));
        const auto y0 = static_cast<std::size_t>(std::max(0, y - radius));
        const auto x1 = static_cast<std::size_t>(x + std::min(radius, width - 1 - x)) + 1;
        const auto y1 = static_cast<std::size_t>(y + std::min(radius, height - 1 - y)) + 1;
        return {sum[y1 * stride + x1] - sum[y0 * stride + x1] - sum[y1 * stride + x0] +
                    sum[y0 * stride + x0],
                square[y1 * stride + x1] - square[y0 * stride + x1] - square[y1 * stride + x0] +
                    square[y0 * stride + x0],
                static_cast<int>((x1 - x0) * (y1 - y0))};
    }
};

void FindSpecks(AnalysisImage& image, FrameDefectMetrics& metrics) {
    const SummedLuma table(image);
    std::fill(image.mask.begin(), image.mask.end(), 0);
    for (int y = 0; y < image.height; ++y) {
        for (int x = 0; x < image.width; ++x) {
            const auto outer = table.box(x, y, 5);
            const auto inner = table.box(x, y, 2);
            const int samples = outer.count - inner.count;
            if (samples == 0) {
                continue;
            }
            const double mean = (outer.sum - inner.sum) / samples;
            const double variance = (outer.square - inner.square) / samples - mean * mean;
            const auto pixel = static_cast<std::size_t>(y) * static_cast<std::size_t>(image.width) +
                               static_cast<std::size_t>(x);
            const auto luma = image.luma[pixel];
            image.mask[pixel] = luma >= FrameHealthThresholds::speck_min_luma &&
                                        luma - mean >= FrameHealthThresholds::speck_min_contrast &&
                                        std::sqrt(std::max(0.0, variance)) <=
                                            FrameHealthThresholds::speck_max_background_std
                                    ? 1
                                    : 0;
        }
    }
    std::vector<std::size_t> queue;
    for (std::size_t seed = 0; seed < image.luma.size(); ++seed) {
        if (image.mask[seed] != 1) {
            continue;
        }
        queue.clear();
        queue.push_back(seed);
        image.mask[seed] = 0;
        double brightest = 0.0;
        for (std::size_t head = 0; head < queue.size(); ++head) {
            brightest = std::max(brightest, image.luma[queue[head]]);
            Neighbours(queue[head], image.width, image.height, true, [&](std::size_t next) {
                if (image.mask[next] == 1) {
                    image.mask[next] = 0;
                    queue.push_back(next);
                }
            });
        }
        if (queue.size() <= FrameHealthThresholds::speck_max_area) {
            ++metrics.bright_speck_count;
            metrics.brightest_speck_luma = std::max(metrics.brightest_speck_luma, brightest);
        }
    }
    metrics.bright_speck_per_megapixel = static_cast<double>(metrics.bright_speck_count) * 1e6 /
                                         static_cast<double>(image.luma.size());
}

} // namespace

FrameHealthReport AnalyzeFrameHealth(int width,
                                     int height,
                                     const std::vector<unsigned char>& color_rgb8,
                                     const std::vector<float>& gbuffer_position_rgb16f,
                                     const std::vector<unsigned char>& gbuffer_albedo_rgb8,
                                     const std::vector<float>& color_rgbf,
                                     const FrameHealthThresholds& thresholds) {
    FrameHealthReport report;
    if (width <= 0 || height <= 0) {
        LUMINUMBRA_CORE_ERROR("FrameHealth: invalid frame size {}x{}", width, height);
        return report;
    }
    const auto columns = static_cast<std::size_t>(width);
    const auto rows = static_cast<std::size_t>(height);
    // Bound all RGB sizes and padded double tables before multiplying or allocating.
    const auto maximum = std::numeric_limits<std::size_t>::max();
    if (columns > maximum / rows / 3 || columns + 1 > maximum / (rows + 1) / sizeof(double)) {
        return report;
    }
    const std::size_t pixel_count = columns * rows;
    if (color_rgb8.size() < pixel_count * 3u) {
        LUMINUMBRA_CORE_ERROR("FrameHealth: color buffer too small ({} < {} bytes for {}x{})",
                              color_rgb8.size(),
                              pixel_count * 3u,
                              width,
                              height);
        return report;
    }
    report.width = width;
    report.height = height;
    report.total_pixels = pixel_count;

    const int buckets = std::max(1, thresholds.histogram_buckets);
    report.histogram.resize(static_cast<std::size_t>(buckets));
    for (int i = 0; i < buckets; ++i) {
        auto& h = report.histogram[static_cast<std::size_t>(i)];
        h.lo = static_cast<double>(i) / static_cast<double>(buckets);
        h.hi = static_cast<double>(i + 1) / static_cast<double>(buckets);
    }

    // --- 1. Whole-frame color stats (exact-byte black/white, luma histogram) ---
    // The ground band is bounded by the image and shares the existing pixel scan.
    const auto ground_rows = std::max(std::size_t{1}, static_cast<std::size_t>(0.40 * height));
    const std::size_t ground_pixels = ground_rows * static_cast<std::size_t>(width);
    const auto sky_rows =
        std::max(std::size_t{1}, static_cast<std::size_t>(kFrameHealthSkyBandFraction * height));
    const std::size_t sky_pixels = sky_rows * static_cast<std::size_t>(width);
    double sky_luma_sum = 0.0;
    double ground_luma_sum = 0.0;
    double luma_sum = 0.0;
    double luma_max = 0.0;
    std::uint64_t black_px = 0;
    std::uint64_t white_px = 0;
    for (std::size_t p = 0; p < pixel_count; ++p) {
        const unsigned char r = color_rgb8[p * 3u + 0u];
        const unsigned char g = color_rgb8[p * 3u + 1u];
        const unsigned char b = color_rgb8[p * 3u + 2u];
        if (r == 0 && g == 0 && b == 0)
            ++black_px;
        if (r == 255 && g == 255 && b == 255)
            ++white_px;
        const double luma = LumaOf(r, g, b);
        luma_sum += luma;
        if (p >= pixel_count - sky_pixels) {
            sky_luma_sum += luma;
        }
        if (p < ground_pixels) {
            ground_luma_sum += luma;
        }
        if (luma > luma_max)
            luma_max = luma;
        int bi = static_cast<int>(luma * static_cast<double>(buckets));
        if (bi >= buckets)
            bi = buckets - 1; // luma==1.0 lands in the last (inclusive) bucket
        if (bi < 0)
            bi = 0;
        report.histogram[static_cast<std::size_t>(bi)].pixels++;
    }
    const double inv_total = 1.0 / static_cast<double>(pixel_count);
    report.mean_luminance = luma_sum * inv_total;
    report.sky_band_mean_luminance = sky_luma_sum / static_cast<double>(sky_pixels);
    report.ground_band_mean_luminance = ground_luma_sum / static_cast<double>(ground_pixels);
    report.max_luminance = luma_max;
    report.black_fraction = static_cast<double>(black_px) * inv_total;
    report.white_fraction = static_cast<double>(white_px) * inv_total;
    for (auto& h : report.histogram) {
        h.fraction = static_cast<double>(h.pixels) * inv_total;
    }

    // --- 2. NaN/inf scan (float source only) ----------------------------------
    // An 8-bit back buffer can never carry NaN; this needs the float HDR readback.
    if (color_rgbf.size() >= pixel_count * 3u) {
        std::uint64_t bad = 0;
        const std::size_t n = pixel_count * 3u;
        for (std::size_t i = 0; i < n; ++i) {
            if (!std::isfinite(color_rgbf[i]))
                ++bad;
        }
        report.nan_inf_count = bad;
    }

    // --- 3. G-buffer coverage (not-sky fraction) ------------------------------
    // Position attachment is view-space RGB16F; cleared sky reads (0,0,0). Any
    // non-zero component => geometry rasterized at that pixel. Also accumulate the
    // mean ALBEDO luma over covered pixels (needs both readbacks aligned 1:1).
    const bool have_pos = gbuffer_position_rgb16f.size() >= pixel_count * 3u;
    const bool have_alb = gbuffer_albedo_rgb8.size() >= pixel_count * 3u;
    if (have_pos) {
        report.have_coverage = true;
        std::uint64_t covered = 0;
        double alb_luma_sum = 0.0;
        std::uint64_t alb_covered = 0;
        for (std::size_t p = 0; p < pixel_count; ++p) {
            const float px = gbuffer_position_rgb16f[p * 3u + 0u];
            const float py = gbuffer_position_rgb16f[p * 3u + 1u];
            const float pz = gbuffer_position_rgb16f[p * 3u + 2u];
            const bool is_solid = (px != 0.0f) || (py != 0.0f) || (pz != 0.0f);
            if (is_solid) {
                ++covered;
                if (have_alb) {
                    alb_luma_sum += LumaOf(gbuffer_albedo_rgb8[p * 3u + 0u],
                                           gbuffer_albedo_rgb8[p * 3u + 1u],
                                           gbuffer_albedo_rgb8[p * 3u + 2u]);
                    ++alb_covered;
                }
            }
        }
        report.gbuffer_coverage = static_cast<double>(covered) * inv_total;
        if (have_alb) {
            report.have_albedo = true;
            report.albedo_mean_luminance =
                alb_covered ? alb_luma_sum / static_cast<double>(alb_covered) : 0.0;
        }
    }

    // --- 4. Verdict -----------------------------------------------------------
    // The crux: low luminance is NOT itself a fault — a correct night is dark. We
    // only flag when the EVIDENCE points to a rendering failure rather than a dark
    // scene:
    //   * black_frame: near-zero luma AND (no coverage data says nothing drawn, OR
    //     coverage exists but even the brightest pixel is dead). Pure-black + zero
    //     coverage is the unambiguous "nothing rendered" case.
    //   * unlit: real geometry IS present (coverage high) and its ALBEDO carries
    //     real color, yet the lit frame is black -> light never reached it.
    //   * blown: a large fraction clipped to pure white.
    //   * NaN/inf anywhere is always anomalous.
    FrameHealthVerdict& v = report.verdict;
    const double mean = report.mean_luminance;
    const double maxl = report.max_luminance;
    const bool near_black = mean < thresholds.near_black_mean_luma;
    const bool dead = maxl < thresholds.dead_max_luma;

    if (report.have_coverage) {
        // We KNOW whether anything was drawn.
        const bool nothing_drawn = report.gbuffer_coverage < thresholds.min_expected_coverage;
        if (near_black && (nothing_drawn || dead)) {
            v.likely_black_frame = true;
            v.reason =
                nothing_drawn
                    ? "near-zero luminance with near-zero gbuffer coverage (nothing rendered)"
                    : "near-zero luminance and dead max luminance despite gbuffer coverage";
        }
        // Unlit: plenty of geometry, real albedo, but black result.
        if (!v.likely_black_frame && report.gbuffer_coverage >= thresholds.unlit_min_coverage &&
            report.have_albedo &&
            report.albedo_mean_luminance >= thresholds.unlit_min_albedo_luma &&
            mean < thresholds.unlit_max_result_luma) {
            v.likely_unlit = true;
            v.reason = "geometry + albedo present but lit result is near-black (lighting failed)";
        }
    } else {
        // No coverage info: fall back to color-only. Pure-black buffer (high black
        // fraction) at near-zero luma is the only thing we can confidently flag;
        // a merely-dim frame is left alone to avoid false-positives on real night.
        if (near_black && dead && report.black_fraction > 0.98) {
            v.likely_black_frame = true;
            v.reason = "near-fully-black frame with dead max luminance (no gbuffer to confirm)";
        }
    }

    if (report.white_fraction >= thresholds.blown_white_fraction) {
        v.likely_blown = true;
        if (v.reason.empty())
            v.reason = "majority of frame clipped to pure white (blown/overbright)";
    }

    if (report.nan_inf_count > 0) {
        if (v.reason.empty())
            v.reason = "NaN/inf present in color buffer";
        else
            v.reason += "; NaN/inf present in color buffer";
    }

    v.anomalous =
        v.likely_black_frame || v.likely_unlit || v.likely_blown || (report.nan_inf_count > 0);
    if (!v.anomalous && v.reason.empty())
        v.reason = "nominal";

    auto image = Downsample(width, height, color_rgb8);
    if (!image.luma.empty()) {
        report.defects.analysis_width = image.width;
        report.defects.analysis_height = image.height;
        FindEdgeBlack(image, report.defects);
        FindSpecks(image, report.defects);
    }
    report.ok = true;
    return report;
}

std::string FrameHealthToJson(const FrameHealthReport& report) {
    return FrameHealthToJson(report, false);
}

std::string FrameHealthToJson(const FrameHealthReport& report, bool bright_specks_evaluated) {
    nlohmann::json j;
    j["schema"] = "luminumbra.frame_health.v1";
    j["width"] = report.width;
    j["height"] = report.height;
    j["total_pixels"] = report.total_pixels;
    j["mean_luminance"] = report.mean_luminance;
    j["sky_band_mean_luminance"] = report.sky_band_mean_luminance;
    j["ground_band_mean_luminance"] = report.ground_band_mean_luminance;
    j["max_luminance"] = report.max_luminance;
    j["black_fraction"] = report.black_fraction;
    j["white_fraction"] = report.white_fraction;
    j["nan_inf_count"] = report.nan_inf_count;
    const auto& metrics = report.defects;
    const auto& edge = metrics.edge_black;
    j["analysis_width"] = metrics.analysis_width;
    j["analysis_height"] = metrics.analysis_height;
    j["edge_black"] = {
        {"pixels", edge.pixels},
        {"fraction", edge.fraction},
        {"bbox", {edge.x0, edge.y0, edge.x1, edge.y1}},
        {"ring_luma", edge.ring_luma},
        {"touches",
         {{"left", edge.left}, {"right", edge.right}, {"top", edge.top}, {"bottom", edge.bottom}}}};
    j["bright_specks"] = {{"count", metrics.bright_speck_count},
                          {"per_megapixel", metrics.bright_speck_per_megapixel},
                          {"brightest_luma", metrics.brightest_speck_luma},
                          {"evaluated", bright_specks_evaluated}};

    j["have_coverage"] = report.have_coverage;
    j["gbuffer_coverage"] = report.gbuffer_coverage;
    j["have_albedo"] = report.have_albedo;
    j["albedo_mean_luminance"] = report.albedo_mean_luminance;

    nlohmann::json hist = nlohmann::json::array();
    for (const auto& h : report.histogram) {
        nlohmann::json hj;
        hj["lo"] = h.lo;
        hj["hi"] = h.hi;
        hj["pixels"] = h.pixels;
        hj["fraction"] = h.fraction;
        hist.push_back(std::move(hj));
    }
    j["luma_histogram"] = std::move(hist);

    nlohmann::json verdict;
    verdict["likely_black_frame"] = report.verdict.likely_black_frame;
    verdict["likely_unlit"] = report.verdict.likely_unlit;
    verdict["likely_blown"] = report.verdict.likely_blown;
    verdict["likely_edge_black_wedge"] = report.defects.likely_edge_black_wedge();
    verdict["likely_bright_specks"] =
        bright_specks_evaluated && report.defects.bright_speck_per_megapixel >=
                                       FrameHealthThresholds::speck_flag_per_megapixel;
    verdict["anomalous"] = report.verdict.anomalous;
    verdict["reason"] = report.verdict.reason;
    j["verdict"] = std::move(verdict);

    return j.dump(2);
}

} // namespace Luminumbra::Rendering
