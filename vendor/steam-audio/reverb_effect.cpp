//
// Copyright 2017-2023 Valve Corporation.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//

// Modified Steam Audio core subset. See README.md for the source revision and changes.

#include "reverb_effect.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

namespace ipl {

void Delay::resize(int delay) {
    mRingBuffer.resize(static_cast<std::size_t>(delay));
    reset();
}

void Delay::reset() {
    std::fill(mRingBuffer.begin(), mRingBuffer.end(), 0.0f);
    mCursor = 0;
    mReadCursor = 0;
}

void Delay::get(int numSamples, float* out) {
    if (mReadCursor + (numSamples - 1) < static_cast<int>(mRingBuffer.size())) {
        std::memcpy(out, &mRingBuffer[mReadCursor], numSamples * sizeof(float));
        mReadCursor += numSamples;
        if (mReadCursor >= static_cast<int>(mRingBuffer.size())) {
            mReadCursor -= static_cast<int>(mRingBuffer.size());
        }
    } else {
        auto size1 = static_cast<int>(mRingBuffer.size()) - mReadCursor;
        auto size2 = numSamples - size1;
        std::memcpy(out, &mRingBuffer[mReadCursor], size1 * sizeof(float));
        std::memcpy(&out[size1], &mRingBuffer[0], size2 * sizeof(float));
        mReadCursor = size2;
    }
}

void Delay::put(int numSamples, const float* in) {
    if (mCursor + (numSamples - 1) < static_cast<int>(mRingBuffer.size())) {
        std::memcpy(&mRingBuffer[mCursor], in, numSamples * sizeof(float));
        mCursor += numSamples;
        if (mCursor >= static_cast<int>(mRingBuffer.size())) {
            mCursor -= static_cast<int>(mRingBuffer.size());
        }
    } else {
        auto size1 = static_cast<int>(mRingBuffer.size()) - mCursor;
        auto size2 = numSamples - size1;
        std::memcpy(&mRingBuffer[mCursor], in, size1 * sizeof(float));
        std::memcpy(&mRingBuffer[0], &in[size1], size2 * sizeof(float));
        mCursor = size2;
    }
}

void Allpass::resize(int delay, float gain) {
    mDelay.resize(delay);
    mB0 = -gain;
    mAm = -gain;
}

void Allpass::reset() {
    mDelay.reset();
}

float Allpass::apply(float x) {
    auto vm = 0.0f;
    mDelay.get(1, &vm);
    auto v = x - mAm * vm;
    mDelay.put(1, &v);
    return mB0 * v + vm;
}

IIR2 IIR2::lowShelf(double cutoffFrequency, double gain, int samplingRate) {
    constexpr double Q = 0.707;
    IIR2 result;

    const auto w0 = 2.0 * std::numbers::pi * cutoffFrequency / samplingRate;
    const auto cw0 = std::cos(w0);
    const auto sw0 = std::sin(w0);
    const auto alpha = sw0 / (2.0 * Q);
    const auto A = std::sqrt(gain);

    auto a0 = (A + 1.0f) + (A - 1.0f) * cw0 + 2.0 * std::sqrt(A) * alpha;
    result.a1 = -2.0 * ((A - 1.0f) + (A + 1.0f) * cw0);
    result.a2 = (A + 1.0f) + (A - 1.0f) * cw0 - 2.0 * std::sqrt(A) * alpha;

    result.b0 = A * ((A + 1.0f) - (A - 1.0f) * cw0 + 2.0 * std::sqrt(A) * alpha);
    result.b1 = 2.0 * A * ((A - 1.0f) - (A + 1.0f) * cw0);
    result.b2 = A * ((A + 1.0f) - (A - 1.0f) * cw0 - 2.0 * std::sqrt(A) * alpha);

    result.a1 /= a0;
    result.a2 /= a0;
    result.b0 /= a0;
    result.b1 /= a0;
    result.b2 /= a0;

    return result;
}

IIR2 IIR2::highShelf(double cutoffFrequency, double gain, int samplingRate) {
    constexpr double Q = 0.707;
    IIR2 result;

    const auto w0 = 2.0 * std::numbers::pi * cutoffFrequency / samplingRate;
    const auto cw0 = std::cos(w0);
    const auto sw0 = std::sin(w0);
    const auto alpha = sw0 / (2.0 * Q);
    const auto A = std::sqrt(gain);

    auto a0 = (A + 1.0) - (A - 1.0) * cw0 + 2.0 * std::sqrt(A) * alpha;
    result.a1 = 2.0 * ((A - 1.0) - (A + 1.0) * cw0);
    result.a2 = (A + 1.0) - (A - 1.0) * cw0 - 2.0 * std::sqrt(A) * alpha;

    result.b0 = A * ((A + 1.0) + (A - 1.0) * cw0 + 2.0 * std::sqrt(A) * alpha);
    result.b1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * cw0);
    result.b2 = A * ((A + 1.0) + (A - 1.0) * cw0 - 2.0 * std::sqrt(A) * alpha);

    result.a1 /= a0;
    result.a2 /= a0;
    result.b0 /= a0;
    result.b1 /= a0;
    result.b2 /= a0;

    return result;
}

void IIR2Filterer::setFilter(const IIR2& filter, int rampSamples) {
    mRemaining = rampSamples;
    if (rampSamples == 0) {
        mFilter = filter;
        return;
    }
    mStep.a1 = (filter.a1 - mFilter.a1) / rampSamples;
    mStep.a2 = (filter.a2 - mFilter.a2) / rampSamples;
    mStep.b0 = (filter.b0 - mFilter.b0) / rampSamples;
    mStep.b1 = (filter.b1 - mFilter.b1) / rampSamples;
    mStep.b2 = (filter.b2 - mFilter.b2) / rampSamples;
}

float IIR2Filterer::apply(float in) {
    if (mRemaining > 0) {
        --mRemaining;
        mFilter.a1 += mStep.a1;
        mFilter.a2 += mStep.a2;
        mFilter.b0 += mStep.b0;
        mFilter.b1 += mStep.b1;
        mFilter.b2 += mStep.b2;
    }
    const double x = in;
    auto y = mFilter.b0 * x + mFilter.b1 * mXm1 + mFilter.b2 * mXm2 - mFilter.a1 * mYm1 -
             mFilter.a2 * mYm2;
    mXm2 = mXm1;
    mXm1 = x;
    mYm2 = mYm1;
    mYm1 = std::abs(y) < 1e-30 ? 0.0 : y;

    return static_cast<float>(mYm1);
}

ReverbEffect::ReverbEffect(int samplingRate, float delayScale)
    : mSamplingRate(samplingRate) {
    calcDelaysForReverbTime(delayScale);
    for (auto i = 0; i < kNumDelays; ++i) {
        mDelayLines[i].resize(mDelayValues[i]);
    }

    mAllpass[0].resize(225, 0.5f);
    mAllpass[1].resize(341, 0.5f);
    mAllpass[2].resize(441, 0.5f);
    mAllpass[3].resize(556, 0.5f);
    reset();
}

void ReverbEffect::reset() {
    for (auto i = 0; i < kNumDelays; ++i) {
        mDelayLines[i].reset();
    }

    for (auto i = 0; i < kNumAllpasses; ++i) {
        mAllpass[i].reset();
    }

    for (auto& line : mAbsorptive)
        for (auto& filter : line)
            filter = {};
    mPrevReverb = {};
}

void ReverbEffect::apply(const ReverbTimes& reverbTimes, const Frame& in, Frame& out) {
    if (mPrevReverb != reverbTimes) {
        const int ramp = mPrevReverb.front() == 0 ? 0 : kFrameSize;
        for (auto i = 0; i < kNumDelays; ++i) {
            float gains[3];
            calcAbsorptiveGains(reverbTimes.data(), mDelayValues[i], gains);

            // Factor the midband gain out of both shelves. Equal RT60s now give
            // exactly flat feedback, including at the two crossover frequencies.
            auto low = IIR2::lowShelf(800, gains[0] / gains[1], mSamplingRate);
            low.b0 *= gains[1];
            low.b1 *= gains[1];
            low.b2 *= gains[1];
            mAbsorptive[i][0].setFilter(low, ramp);
            mAbsorptive[i][1].setFilter(IIR2::highShelf(8000, gains[2] / gains[1], mSamplingRate),
                                        ramp);
        }
        mPrevReverb = reverbTimes;
    }

    for (auto i = 0; i < kNumDelays; ++i) {
        mDelayLines[i].get(kFrameSize, mXOld[i]);
        for (float& x : mXOld[i]) {
            x = mAbsorptive[i][0].apply(x);
            x = mAbsorptive[i][1].apply(x);
        }
    }

    float xOld[kNumDelays];
    float xNew[kNumDelays];
    for (auto i = 0; i < kFrameSize; ++i) {
        for (auto j = 0; j < kNumDelays; ++j)
            xOld[j] = mXOld[j][i];

        multiplyHadamardMatrix(xOld, xNew);

        for (auto j = 0; j < kNumDelays; ++j)
            mXNew[j][i] = xNew[j] + in[i];
    }

    for (auto i = 0; i < kNumDelays; ++i)
        mDelayLines[i].put(kFrameSize, mXNew[i]);

    for (auto i = 1; i < kNumDelays; ++i)
        for (auto j = 0; j < kFrameSize; ++j)
            mXOld[0][j] += mXOld[i][j];

    for (auto i = 0; i < kFrameSize; ++i) {
        auto x = mXOld[0][i] * (1.0f / kNumDelays);
        for (auto j = 0; j < kNumAllpasses; ++j)
            x = mAllpass[j].apply(x);
        out[i] = x;
    }
}

void ReverbEffect::calcDelaysForReverbTime(float reverbTime) {
    int const primes[kNumDelays] = {2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37, 41, 43, 47, 53};

    auto delaySum = 0.15f * reverbTime * static_cast<float>(mSamplingRate);
    auto delayMin = static_cast<int>(delaySum / kNumDelays);

    for (auto i = 0; i < kNumDelays; ++i) {
        const auto offset = (i * 37) % 101;
        mDelayValues[i] = std::max(kFrameSize, nextPowerOfPrime(delayMin + offset, primes[i]));
    }
}

void ReverbEffect::calcAbsorptiveGains(const float* reverbTimes, int delay, float* gains) {
    for (auto i = 0; i < 3; ++i) {
        // Note: Limit the gains to avoid instability in IIR filter.
        gains[i] = std::max(std::exp(-(6.91f * static_cast<float>(delay)) /
                                     (reverbTimes[i] * static_cast<float>(mSamplingRate))),
                            sMinAbsorptiveGain);
    }
}

void ReverbEffect::multiplyHadamardMatrix(const float* in, float* out) {
    out[0] = in[0] + in[1] + in[2] + in[3] + in[4] + in[5] + in[6] + in[7] + in[8] + in[9] +
             in[10] + in[11] + in[12] + in[13] + in[14] + in[15];
    out[1] = in[0] - in[1] + in[2] - in[3] + in[4] - in[5] + in[6] - in[7] + in[8] - in[9] +
             in[10] - in[11] + in[12] - in[13] + in[14] - in[15];
    out[2] = in[0] + in[1] - in[2] - in[3] + in[4] + in[5] - in[6] - in[7] + in[8] + in[9] -
             in[10] - in[11] + in[12] + in[13] - in[14] - in[15];
    out[3] = in[0] - in[1] - in[2] + in[3] + in[4] - in[5] - in[6] + in[7] + in[8] - in[9] -
             in[10] + in[11] + in[12] - in[13] - in[14] + in[15];
    out[4] = in[0] + in[1] + in[2] + in[3] - in[4] - in[5] - in[6] - in[7] + in[8] + in[9] +
             in[10] + in[11] - in[12] - in[13] - in[14] - in[15];
    out[5] = in[0] - in[1] + in[2] - in[3] - in[4] + in[5] - in[6] + in[7] + in[8] - in[9] +
             in[10] - in[11] - in[12] + in[13] - in[14] + in[15];
    out[6] = in[0] + in[1] - in[2] - in[3] - in[4] - in[5] + in[6] + in[7] + in[8] + in[9] -
             in[10] - in[11] - in[12] - in[13] + in[14] + in[15];
    out[7] = in[0] - in[1] - in[2] + in[3] - in[4] + in[5] + in[6] - in[7] + in[8] - in[9] -
             in[10] + in[11] - in[12] + in[13] + in[14] - in[15];
    out[8] = in[0] + in[1] + in[2] + in[3] + in[4] + in[5] + in[6] + in[7] - in[8] - in[9] -
             in[10] - in[11] - in[12] - in[13] - in[14] - in[15];
    out[9] = in[0] - in[1] + in[2] - in[3] + in[4] - in[5] + in[6] - in[7] - in[8] + in[9] -
             in[10] + in[11] - in[12] + in[13] - in[14] + in[15];
    out[10] = in[0] + in[1] - in[2] - in[3] + in[4] + in[5] - in[6] - in[7] - in[8] - in[9] +
              in[10] + in[11] - in[12] - in[13] + in[14] + in[15];
    out[11] = in[0] - in[1] - in[2] + in[3] + in[4] - in[5] - in[6] + in[7] - in[8] + in[9] +
              in[10] - in[11] - in[12] + in[13] + in[14] - in[15];
    out[12] = in[0] + in[1] + in[2] + in[3] - in[4] - in[5] - in[6] - in[7] - in[8] - in[9] -
              in[10] - in[11] + in[12] + in[13] + in[14] + in[15];
    out[13] = in[0] - in[1] + in[2] - in[3] - in[4] + in[5] - in[6] + in[7] - in[8] + in[9] -
              in[10] + in[11] + in[12] - in[13] + in[14] - in[15];
    out[14] = in[0] + in[1] - in[2] - in[3] - in[4] - in[5] + in[6] + in[7] - in[8] - in[9] +
              in[10] + in[11] + in[12] + in[13] - in[14] - in[15];
    out[15] = in[0] - in[1] - in[2] + in[3] - in[4] + in[5] + in[6] - in[7] - in[8] + in[9] +
              in[10] - in[11] + in[12] - in[13] - in[14] + in[15];

    for (auto i = 0; i < kNumDelays; ++i) {
        out[i] = out[i] * 0.25f;
    }
}

int ReverbEffect::nextPowerOfPrime(int x, int p) {
    auto m = static_cast<int>(
        std::round(std::log(static_cast<float>(x)) / std::log(static_cast<float>(p))));
    return static_cast<int>(std::pow(p, m));
}

} // namespace ipl
