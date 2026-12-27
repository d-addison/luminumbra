#include "audio/SoundFileDecoder.h"

#include "audio/Spatializer.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace Luminumbra::Client::Audio {
namespace {
constexpr std::size_t kChunkFrames = 16384;
} // namespace

SoundClipDecoder MakeSoundFileDecoder(std::string root, ma_vfs* vfs, std::size_t max_frames) {
    return [root = std::move(root), vfs, max_frames](const std::string& path, SoundClip& clip) {
        const std::string full = root + path;
        auto config = ma_decoder_config_init(ma_format_f32, 0, kMixSampleRate);
        ma_decoder decoder;
        if (ma_decoder_init_vfs(vfs, full.c_str(), &config, &decoder) != MA_SUCCESS)
            return false;
        const ma_uint32 channels = decoder.outputChannels;
        bool complete = channels == 1 || channels == 2;
        std::vector<float> samples;
        while (complete) {
            const std::size_t have = samples.size();
            // Read at most one frame past the limit: that frame is how a too-long file is told.
            const std::size_t want = std::min(kChunkFrames, max_frames + 1 - have / channels);
            samples.resize(have + want * channels);
            ma_uint64 read = 0;
            const auto result =
                ma_decoder_read_pcm_frames(&decoder, samples.data() + have, want, &read);
            samples.resize(have + static_cast<std::size_t>(read) * channels);
            if (samples.size() / channels > max_frames)
                complete = false;
            else if (result == MA_AT_END || (result == MA_SUCCESS && read == 0))
                break;
            else if (result != MA_SUCCESS)
                complete = false;
        }
        ma_decoder_uninit(&decoder);
        if (!complete || samples.empty() ||
            !std::ranges::all_of(samples, [](float x) { return std::isfinite(x); }))
            return false;
        clip.channels = channels;
        clip.samples = std::move(samples);
        return true;
    };
}

} // namespace Luminumbra::Client::Audio
