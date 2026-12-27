#include "audio/VoiceMaskFilter.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <utility>

#include <nlohmann/json.hpp>

namespace Luminumbra::Client::Audio {
namespace {

using Json = nlohmann::json;

constexpr std::size_t kMaxNameBytes = 64;
constexpr std::size_t kMaxVoices = 64;
constexpr std::size_t kMaxMasks = 16;

struct Refusal {
    std::string message;
};

std::string KeyOf(std::string_view voice, std::string_view mask) {
    std::string key(voice);
    key.push_back('\x1f');
    key.append(mask);
    return key;
}

bool IsName(const std::string& text) noexcept {
    return !text.empty() && text.size() <= kMaxNameBytes && std::ranges::all_of(text, [](char c) {
        return static_cast<unsigned char>(c) > 0x20 && static_cast<unsigned char>(c) < 0x7F;
    });
}

float Number(const Json& object, const char* name, float low, float high) {
    const auto found = object.find(name);
    if (found == object.end())
        throw Refusal{std::string("mask filter has no '") + name + "'"};
    if (!found->is_number() || found->is_boolean())
        throw Refusal{std::string("'") + name + "' is not a number"};
    const double value = found->get<double>();
    if (!std::isfinite(value) || value < low || value > high)
        throw Refusal{std::string("'") + name + "' is outside its limits"};
    return static_cast<float>(value);
}

} // namespace

const VoiceMaskFilter* VoiceMaskFilters::Find(std::string_view voice, std::string_view mask) const {
    const auto found = filters_.find(KeyOf(voice, mask));
    return found == filters_.end() ? nullptr : &found->second;
}

void VoiceMaskFilters::Set(std::string_view voice,
                           std::string_view mask,
                           const VoiceMaskFilter& filter) {
    filters_[KeyOf(voice, mask)] = filter;
}

VoiceMaskFiltersParse ParseVoiceMaskFilters(std::string_view json_text) {
    VoiceMaskFiltersParse result;
    try {
        if (json_text.size() > kVoiceSetMaxBytes)
            throw Refusal{"voices.json is too large"};
        const Json document = Json::parse(json_text.begin(), json_text.end(), nullptr, false);
        if (document.is_discarded() || !document.is_object())
            throw Refusal{"voices.json is not a JSON object"};
        const auto schema = document.find("schema");
        if (schema == document.end() || !schema->is_string() ||
            schema->get<std::string>() != kVoiceSetSchema)
            throw Refusal{"voices.json has the wrong schema"};
        const auto voices = document.find("voices");
        if (voices == document.end() || !voices->is_array() || voices->size() > kMaxVoices)
            throw Refusal{"voices is not a list of at most 64"};
        VoiceMaskFilters table;
        for (const Json& voice : *voices) {
            const auto id = voice.is_object() ? voice.find("id") : voice.end();
            if (!voice.is_object() || id == voice.end() || !id->is_string() ||
                !IsName(id->get<std::string>()))
                throw Refusal{"a voice has no usable id"};
            const auto filters = voice.find("mask_filters");
            if (filters == voice.end())
                continue;
            const auto masks = voice.find("masks");
            if (!filters->is_object() || filters->size() > kMaxMasks || masks == voice.end() ||
                !masks->is_array())
                throw Refusal{"mask_filters is not an object of at most 16 masks"};
            for (const auto& [mask, entry] : filters->items()) {
                bool declared = false;
                for (const Json& name : *masks)
                    if (name.is_string() && name.get<std::string>() == mask) {
                        declared = true;
                        break;
                    }
                if (!declared || !IsName(mask) || !entry.is_object())
                    throw Refusal{"a mask filter is for a mask the voice does not declare"};
                if (entry.size() != 3)
                    throw Refusal{"a mask filter has fields other than the three it needs"};
                VoiceMaskFilter filter;
                filter.pitch_ratio =
                    Number(entry, "pitch_ratio", kMaskPitchRatioMin, kMaskPitchRatioMax);
                filter.lowpass_hz =
                    Number(entry, "lowpass_hz", kMaskLowpassMinHz, kMaskLowpassMaxHz);
                filter.gain_db = Number(entry, "gain_db", kMaskGainMinDb, kMaskGainMaxDb);
                table.Set(id->get<std::string>(), mask, filter);
            }
        }
        result.filters = std::move(table);
    } catch (const Refusal& refusal) {
        result.error = refusal.message;
    } catch (const std::exception&) {
        result.error = "voices.json could not be read";
    }
    return result;
}

float CoverForLowpassHz(float hz) noexcept {
    return std::clamp((kOpenLowpassHz - hz) / (kOpenLowpassHz - kMaskLowpassMinHz), 0.0f, 1.0f);
}

void ApplyVoiceMaskFilter(const VoiceMaskFilter& filter, SoundState& state) noexcept {
    state.pitch *= filter.pitch_ratio;
    state.gain_db += filter.gain_db;
    // Cover is the one low-pass of the slot: a muffling already on the request (indoors, say) and
    // the mask both want it, and two low-passes in a row leave the lower cutoff, i.e. the larger
    // Cover.
    float& cover = state.parameters[static_cast<std::size_t>(SoundParameter::Cover)];
    cover = std::max(cover, CoverForLowpassHz(filter.lowpass_hz));
}

} // namespace Luminumbra::Client::Audio
