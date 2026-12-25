#include "game/WildlifeFlight.h"

#include <cmath>
#include <initializer_list>

namespace Luminumbra::Client {
namespace {
using Components::CreatureFlightMode;
using luminumbra::animation::AnimationClip;

bool Has(const FlightClips& clips, FlightClip which) {
    const auto* clip = FlightClipOf(clips, which);
    return clip != nullptr && clip->duration > 0.0f;
}

// The first clip of the chain the species has, or None.
FlightClip FirstOf(const FlightClips& clips, std::initializer_list<FlightClip> chain) {
    for (const auto which : chain)
        if (Has(clips, which))
            return which;
    return FlightClip::None;
}

FlightClip Steady(const FlightClips& clips, CreatureFlightMode mode) {
    switch (mode) {
        case CreatureFlightMode::TakingOff:
            return FirstOf(clips, {FlightClip::TakeOff, FlightClip::Fly, FlightClip::Glide});
        case CreatureFlightMode::Flying:
            return FirstOf(clips, {FlightClip::Fly, FlightClip::Glide, FlightClip::TakeOff});
        case CreatureFlightMode::Circling:
            return FirstOf(clips, {FlightClip::Glide, FlightClip::Fly, FlightClip::TakeOff});
        case CreatureFlightMode::Landing:
            return FirstOf(clips, {FlightClip::Land, FlightClip::Glide, FlightClip::Fly});
        case CreatureFlightMode::Grounded:
            break;
    }
    return FlightClip::None;
}

bool Loops(FlightClip which) {
    return which == FlightClip::Fly || which == FlightClip::Glide;
}

bool Airborne(CreatureFlightMode mode) {
    return mode != CreatureFlightMode::Grounded;
}

void Start(FlightPlayback& playback, FlightClip which) {
    playback.clip = which;
    playback.time = 0.0f;
}
} // namespace

const AnimationClip* FlightClipOf(const FlightClips& clips, FlightClip which) {
    switch (which) {
        case FlightClip::Fold:
            return &clips.fold;
        case FlightClip::Unfold:
            return &clips.unfold;
        case FlightClip::TakeOff:
            return &clips.take_off;
        case FlightClip::Fly:
            return &clips.fly;
        case FlightClip::Glide:
            return &clips.glide;
        case FlightClip::Land:
            return &clips.land;
        case FlightClip::None:
            break;
    }
    return nullptr;
}

void StepFlight(FlightPlayback& playback,
                const FlightClips& clips,
                CreatureFlightMode mode,
                float dt) {
    if (!clips.any()) {
        playback = {};
        return;
    }
    if (!playback.seen || mode != playback.mode) {
        const bool before = playback.seen;
        const auto from = playback.mode;
        playback.seen = true;
        playback.mode = mode;
        if (mode == CreatureFlightMode::Grounded) {
            // Wings close after a landing; an animal first seen on the ground has them closed.
            const bool landed = before && Airborne(from) && Has(clips, FlightClip::Fold);
            Start(playback, landed ? FlightClip::Fold : FlightClip::None);
        } else if (mode == CreatureFlightMode::TakingOff && before && !Airborne(from)) {
            Start(
                playback,
                FirstOf(
                    clips,
                    {FlightClip::Unfold, FlightClip::TakeOff, FlightClip::Fly, FlightClip::Glide}));
        } else {
            Start(playback, Steady(clips, mode));
        }
    }
    if (playback.clip == FlightClip::None)
        return;
    const auto* clip = FlightClipOf(clips, playback.clip);
    playback.time += dt;
    if (Loops(playback.clip)) {
        playback.time = std::fmod(playback.time, clip->duration);
        return;
    }
    if (playback.time < clip->duration)
        return;
    // A one-shot clip ended: the wings are open, then the climb; the fold hands back to the ground
    // clips; the others hold their last frame until the simulation moves on.
    if (playback.clip == FlightClip::Unfold)
        Start(playback, Steady(clips, mode));
    else if (playback.clip == FlightClip::Fold)
        Start(playback, FlightClip::None);
    else
        playback.time = clip->duration;
}

} // namespace Luminumbra::Client
