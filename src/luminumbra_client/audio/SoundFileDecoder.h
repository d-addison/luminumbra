#pragma once

#include "audio/SoundClips.h"
#include "audio/Spatializer.h"

#include <cstddef>
#include <string>

#include <miniaudio.h>

namespace Luminumbra::Client::Audio {

// Decodes WAV, FLAC and MP3 files under `root` to 48 kHz. `vfs` may be null; it
// must outlive the clip store and allow use from the store's worker thread.
// A file with more than `max_frames` frames is refused, and decoding stops one frame past
// the limit, so a file that claims or holds more never grows the buffer beyond it. The
// default is the longest clip the engine holds whole (300 s). A voice pack passes the length
// its manifest allows (max_clip_ms at 48 kHz).
inline constexpr std::size_t kSoundFileMaxFrames = std::size_t{kMixSampleRate} * 300;
[[nodiscard]] SoundClipDecoder MakeSoundFileDecoder(std::string root,
                                                    ma_vfs* vfs = nullptr,
                                                    std::size_t max_frames = kSoundFileMaxFrames);

} // namespace Luminumbra::Client::Audio
