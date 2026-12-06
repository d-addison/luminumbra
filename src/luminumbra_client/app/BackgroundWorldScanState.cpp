#include "app/BackgroundWorldScanState.h"

namespace Luminumbra::Client::App {

bool BackgroundWorldScanState::TryClaimDispatch() {
    return !dispatched.exchange(true, std::memory_order_relaxed);
}

BackgroundWorldScanState& GetBackgroundWorldScanState() {
    static BackgroundWorldScanState state;
    return state;
}

void WaitForBackgroundWorldScan(BackgroundWorldScanState& state, Luminumbra::JobSystem& jobs) {
    if (state.handle.counter) {
        jobs.wait(state.handle);
    }
    state.handle = {};
}

void DrainBackgroundWorldScan(BackgroundWorldScanState& state, Luminumbra::JobSystem& jobs) {
    WaitForBackgroundWorldScan(state, jobs);
    state.scan.reset();
    state.dispatched.store(false, std::memory_order_relaxed);
}

void WaitForBackgroundWorldScan(Luminumbra::JobSystem& jobs) {
    WaitForBackgroundWorldScan(GetBackgroundWorldScanState(), jobs);
}

void DrainBackgroundWorldScan(Luminumbra::JobSystem& jobs) {
    DrainBackgroundWorldScan(GetBackgroundWorldScanState(), jobs);
}

} // namespace Luminumbra::Client::App
