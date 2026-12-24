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

#pragma once

#include <array>
#include <vector>

namespace ipl {

class Delay {
public:
    void resize(int delay);
    void reset();
    void get(int numSamples, float* out);
    void put(int numSamples, const float* in);

private:
    std::vector<float> mRingBuffer;
    int mCursor = 0;
    int mReadCursor = 0;
};

class Allpass {
public:
    void resize(int delay, float gain);
    void reset();
    float apply(float x);

private:
    Delay mDelay;
    float mB0 = 0;
    float mAm = 0;
};

class IIR2 {
public:
    double a1 = 0;
    double a2 = 0;
    double b0 = 1;
    double b1 = 0;
    double b2 = 0;

    static IIR2 lowShelf(double cutoffFrequency, double gain, int samplingRate);
    static IIR2 highShelf(double cutoffFrequency, double gain, int samplingRate);
};

class IIR2Filterer {
public:
    void setFilter(const IIR2& filter, int rampSamples);
    float apply(float in);

private:
    IIR2 mFilter;
    IIR2 mStep;
    int mRemaining = 0;
    double mXm1 = 0;
    double mXm2 = 0;
    double mYm1 = 0;
    double mYm2 = 0;
};

class ReverbEffect {
public:
    static constexpr int kFrameSize = 128;
    using Frame = std::array<float, kFrameSize>;
    using ReverbTimes = std::array<float, 3>;

    ReverbEffect(int samplingRate, float delayScale);
    void reset();
    void apply(const ReverbTimes& reverbTimes, const Frame& in, Frame& out);

private:
    static constexpr int kNumDelays = 16;
    static constexpr int kNumAllpasses = 4;
    static constexpr float sMinAbsorptiveGain = 1e-3f;

    int mSamplingRate;
    int mDelayValues[kNumDelays]{};
    Delay mDelayLines[kNumDelays];
    Allpass mAllpass[kNumAllpasses];
    IIR2Filterer mAbsorptive[kNumDelays][2];
    ReverbTimes mPrevReverb{};
    float mXOld[kNumDelays][kFrameSize]{};
    float mXNew[kNumDelays][kFrameSize]{};

    void calcDelaysForReverbTime(float reverbTime);
    void calcAbsorptiveGains(const float* reverbTimes, int delay, float* gains);
    static void multiplyHadamardMatrix(const float* in, float* out);
    static int nextPowerOfPrime(int x, int p);
};

} // namespace ipl
