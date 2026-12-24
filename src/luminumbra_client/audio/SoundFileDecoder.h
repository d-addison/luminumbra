#pragma once

#include "audio/SoundClips.h"

#include <string>

#include <miniaudio.h>

namespace Luminumbra::Client::Audio {

// Decodes WAV, FLAC and MP3 files under `root` to 48 kHz. `vfs` may be null; it
// must outlive the clip store and allow use from the store's worker thread.
[[nodiscard]] SoundClipDecoder MakeSoundFileDecoder(std::string root, ma_vfs* vfs = nullptr);

} // namespace Luminumbra::Client::Audio
