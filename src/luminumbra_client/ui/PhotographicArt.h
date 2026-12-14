#pragma once

#include "TgaTexture.h"
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>

namespace Luminumbra::Client::UiTexture {

// Original line drawings on a 24-unit grid. Keep the masks white and
// premultiplied so the RCSS image-color can tint them in any state.
class Drawing {
public:
    explicit Drawing(int size)
        : scale(static_cast<float>(size) / 24.0f) {
        image.width = image.height = size;
        image.pixels.resize(RgbaByteCount(size, size));
    }
    TgaImage image;
    void Line(float x, float y, float u, float v, float width = 1.45f) {
        const float dx = u - x, dy = v - y;
        Stroke(
            [=](float a, float b) {
                const float t =
                    std::clamp(((a - x) * dx + (b - y) * dy) / (dx * dx + dy * dy), 0.0f, 1.0f);
                return std::hypot(a - x - dx * t, b - y - dy * t);
            },
            width);
    }
    void Ring(float x, float y, float radius, float width = 1.45f) {
        Stroke([=](float a, float b) { return std::abs(std::hypot(a - x, b - y) - radius); },
               width);
    }
    void Box(float x, float y, float u, float v) {
        Line(x, y, u, y);
        Line(x, v, u, v);
        Line(x, y, x, v);
        Line(u, y, u, v);
    }

private:
    float scale;
    template<class Distance>
    void Stroke(Distance distance, float width) {
        std::size_t index = 0;
        for (int y = 0; y < image.height; ++y) {
            for (int x = 0; x < image.width; ++x) {
                const float d = distance((static_cast<float>(x) + 0.5f) / scale,
                                         (static_cast<float>(y) + 0.5f) / scale);
                const float coverage = std::clamp(0.5f + (width * 0.5f - d) * scale, 0.0f, 1.0f);
                const auto value =
                    std::max(image.pixels[index], static_cast<unsigned char>(coverage * 255));
                for (int c = 0; c < 4; ++c)
                    image.pixels[index++] = value;
            }
        }
    }
};

inline TgaImage Glyph(std::string_view name) {
    Drawing d(name == "aperture" ? 192 : 72);
    if (name == "aperture") {
        d.Ring(12, 12, 8.7f, 0.24f);
        d.Ring(12, 12, 7.6f, 0.48f);
        for (int i = 0; i < 8; ++i) {
            const float a = static_cast<float>(i) * 0.78539816f;
            const float x = std::cos(a), y = std::sin(a);
            d.Line(12 + 7.6f * x, 12 + 7.6f * y, 12 + 2 * x - 3 * y, 12 + 2 * y + 3 * x, 0.37f);
            const float end = i % 2 == 0 ? 11.8f : 10.0f;
            d.Line(12 + 9.4f * x, 12 + 9.4f * y, 12 + end * x, 12 + end * y, 0.35f);
        }
        d.Line(12, 9.8f, 12, 14.2f, 0.45f);
        d.Line(10.5f, 12, 13.5f, 12, 0.45f);
        d.Ring(12, 12, 0.42f, 0.84f);
    } else if (name == "new") {
        d.Ring(12, 12, 9);
        d.Line(8, 12, 16, 12);
        d.Line(12, 8, 12, 16);
    } else if (name == "continue") {
        d.Line(6, 4, 19, 12);
        d.Line(19, 12, 6, 20);
        d.Line(6, 4, 6, 20);
    } else if (name == "gallery" || name == "graphics") {
        if (name == "gallery")
            d.Box(2, 4, 22, 20);
        d.Ring(15.5f, 8.5f, 1.7f);
        d.Line(3, 18, 9, 10);
        d.Line(9, 10, 16, 19);
        d.Line(14, 16, 18, 13);
        d.Line(18, 13, 21, 17);
        if (name == "graphics")
            d.Line(2, 19, 22, 19);
    } else if (name == "settings" || name == "controls") {
        for (int i = 0; i < 3; ++i) {
            const float x = i == 1 ? 15.5f : 8.5f, y = static_cast<float>(6 + i * 6);
            d.Ring(x, y, 2.1f);
            d.Line(3, y, x - 2, y);
            d.Line(x + 2, y, 21, y);
        }
    } else if (name == "display") {
        d.Box(2, 4, 22, 17);
        d.Line(12, 17, 12, 20);
        d.Line(8, 20, 16, 20);
    } else if (name == "audio") {
        d.Line(3, 9, 3, 15);
        d.Line(3, 9, 7, 9);
        d.Line(7, 9, 12, 4);
        d.Line(12, 4, 12, 20);
        d.Line(12, 20, 7, 15);
        d.Line(7, 15, 3, 15);
        d.Line(16, 9, 17, 12);
        d.Line(17, 12, 16, 15);
        d.Line(19, 6, 21, 12);
        d.Line(21, 12, 19, 18);
    } else if (name == "accessibility") {
        d.Ring(12, 4, 2);
        d.Line(4, 8, 12, 10);
        d.Line(12, 10, 20, 8);
        d.Line(12, 10, 12, 14);
        d.Line(12, 14, 7, 21);
        d.Line(12, 14, 17, 21);
    } else if (name == "quit") {
        d.Line(11, 3, 3, 3);
        d.Line(3, 3, 3, 21);
        d.Line(3, 21, 11, 21);
        d.Line(10, 12, 21, 12);
        d.Line(17, 8, 21, 12);
        d.Line(17, 16, 21, 12);
    } else if (name == "arrow") {
        d.Line(2, 12, 21, 12);
        d.Line(15, 6, 21, 12);
        d.Line(15, 18, 21, 12);
    } else if (name == "star") {
        for (int i = 0; i < 10; ++i) {
            const float angle = static_cast<float>(i) * 0.62831853f;
            const float next = angle + 0.62831853f;
            const float r = i % 2 == 0 ? 10.0f : 4.5f;
            const float t = i % 2 == 0 ? 4.5f : 10.0f;
            d.Line(12 + std::sin(angle) * r,
                   12 - std::cos(angle) * r,
                   12 + std::sin(next) * t,
                   12 - std::cos(next) * t,
                   2);
        }
    } else if (name == "camera") {
        d.Box(2, 7, 22, 20);
        d.Ring(12, 13.5f, 4);
        d.Line(8, 4, 16, 4);
    } else {
        return {};
    }
    return std::move(d.image);
}

// Lora has no Unicode rating glyphs. The codex and shutter use the same marks.
inline std::string PhotoRating(int stars) {
    std::string result;
    for (int i = 0; i < 5; ++i)
        result += i < stars ? R"(<img class="rating earned" src="glyph-star"/>)"
                            : R"(<img class="rating" src="glyph-star"/>)";
    return result;
}

// Two static masks. Motion belongs to the presentation clock through RCSS.
inline TgaImage Film(bool motes) {
    TgaImage result;
    result.width = 1280;
    result.height = 720;
    result.pixels.resize(RgbaByteCount(result.width, result.height));
    std::uint32_t state = 427;
    const auto next = [&]() {
        state = state * 1664525u + 1013904223u;
        return state >> 8;
    };
    if (!motes) {
        for (std::size_t i = 0; i < result.pixels.size(); i += 4) {
            const auto grain = static_cast<unsigned char>(next() % 14);
            result.pixels[i] = result.pixels[i + 1] = result.pixels[i + 2] = grain;
            result.pixels[i + 3] = 15;
        }
    } else {
        for (int i = 0; i < 160; ++i) {
            const int x = static_cast<int>(next() % 1240) + 20,
                      y = static_cast<int>(next() % 680) + 20;
            const float radius = 0.45f + static_cast<float>(next() % 160) / 100;
            const float energy = 0.28f + static_cast<float>(next() % 72) / 100;
            for (int b = -18; b <= 18; ++b) {
                for (int a = -18; a <= 18; ++a) {
                    const float t = static_cast<float>(a * a + b * b) / (radius * radius);
                    const float glow = std::min(1.0f, std::exp(-t) + 0.3f * std::exp(-t * 0.055f));
                    const auto index = static_cast<std::size_t>((y + b) * result.width + x + a) * 4;
                    const auto alpha = static_cast<unsigned char>(255 * energy * glow);
                    std::fill_n(
                        result.pixels.data() + index, 4, std::max(result.pixels[index], alpha));
                }
            }
        }
    }
    return result;
}

inline TgaImage Mask(std::string_view name) {
    if (name.starts_with("glyph-"))
        return Glyph(name.substr(6));
    if (name == "film-grain" || name == "film-motes")
        return Film(name == "film-motes");
    return {};
}

} // namespace Luminumbra::Client::UiTexture
