#include "input/GameInputGamepadBackend.h"

#include <array>
#include <cmath>

#if defined(_WIN32) && defined(LUMINUMBRA_ENABLE_GAMEINPUT)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wrl/client.h>

#if defined(__MINGW32__) && !defined(APP_LOCAL_DEVICE_ID_SIZE)
// Some MinGW winnt.h versions omit this tag. The v4 API only uses pointers to it.
struct APP_LOCAL_DEVICE_ID;
#endif
#include <v4/GameInput.h>

#include <sstream>
#endif

namespace Luminumbra::Client::Input {
namespace {
// GameInputGamepadButtons masks in GamepadButton order, with a hole for Guide.
constexpr auto kButtonMasks = std::to_array<std::uint32_t>({
    0x0004,
    0x0008,
    0x0010,
    0x0020, // A B X Y
    0x0400,
    0x0800,
    0x0002,
    0x0001, // shoulders, View, Menu
    0,
    0x1000,
    0x2000, // Guide (separate), stick clicks
    0x0040,
    0x0200,
    0x0080,
    0x0100, // D-pad clockwise from Up
});
static_assert(kButtonMasks.size() == kGamepadPhysicalButtonCount);
constexpr std::uint32_t kGuideMask = 1;
} // namespace

GamepadRawState ConvertGameInputGamepadState(int device_id, const GameInputPadReading& reading) {
    if (device_id < 0)
        return {};
    GamepadRawState raw;
    raw.connected = true;
    raw.device_id = device_id;
    for (std::size_t i = 0; i < kButtonMasks.size(); ++i)
        raw.buttons.set(i, (reading.buttons & kButtonMasks[i]) != 0);
    raw.buttons.set(static_cast<std::size_t>(GamepadButton::Guide),
                    (reading.system_buttons & kGuideMask) != 0);

    // GameInput already uses positive Y up and zero at trigger rest.
    const auto axis = [&](GamepadAxis index, float value, float minimum) {
        raw.axes[static_cast<std::size_t>(index)] =
            std::isfinite(value) ? std::clamp(value, minimum, 1.0f) : 0.0f;
    };
    axis(GamepadAxis::LeftX, reading.left_x, -1.0f);
    axis(GamepadAxis::LeftY, reading.left_y, -1.0f);
    axis(GamepadAxis::RightX, reading.right_x, -1.0f);
    axis(GamepadAxis::RightY, reading.right_y, -1.0f);
    axis(GamepadAxis::LeftTrigger, reading.left_trigger, 0.0f);
    axis(GamepadAxis::RightTrigger, reading.right_trigger, 0.0f);
    return raw;
}

#if defined(_WIN32) && defined(LUMINUMBRA_ENABLE_GAMEINPUT)
namespace {
namespace gi = GameInput::v4;
using Microsoft::WRL::ComPtr;
using Device = ComPtr<gi::IGameInputDevice>;

static_assert(kButtonMasks == std::to_array<std::uint32_t>({
                                  gi::GameInputGamepadA,
                                  gi::GameInputGamepadB,
                                  gi::GameInputGamepadX,
                                  gi::GameInputGamepadY,
                                  gi::GameInputGamepadLeftShoulder,
                                  gi::GameInputGamepadRightShoulder,
                                  gi::GameInputGamepadView,
                                  gi::GameInputGamepadMenu,
                                  0,
                                  gi::GameInputGamepadLeftThumbstick,
                                  gi::GameInputGamepadRightThumbstick,
                                  gi::GameInputGamepadDPadUp,
                                  gi::GameInputGamepadDPadRight,
                                  gi::GameInputGamepadDPadDown,
                                  gi::GameInputGamepadDPadLeft,
                              }));
static_assert(kGuideMask == gi::GameInputSystemButtonGuide);

class GameInputGamepadBackend final : public IGamepadBackend {
public:
    ~GameInputGamepadBackend() override {
        // Unregister on the host thread drains any callback before its context dies.
        if (m_token != 0)
            m_input->UnregisterCallback(m_token);
    }

    const char* Name() const override {
        return "gameinput";
    }

    bool Initialize(std::string& failure) {
        const char* operation = "GameInputCreate (v4)";
        HRESULT hr = gi::GameInputCreate(m_input.GetAddressOf());
        if (SUCCEEDED(hr)) {
            operation = "RegisterDeviceCallback";
            hr = m_input->RegisterDeviceCallback(
                nullptr, gi::GameInputKindGamepad, &m_pads, OnDevice, &m_token);
        }
        if (SUCCEEDED(hr))
            return true;
        std::ostringstream message;
        message << operation << " failed (HRESULT 0x" << std::hex << static_cast<std::uint32_t>(hr)
                << ')';
        failure = message.str();
        return false;
    }

    GamepadRawState Poll() override {
        const auto pad = m_pads.Primary();
        if (!pad.device || !pad.device->IsConnected())
            return {};

        ComPtr<gi::IGameInputReading> reading;
        gi::GameInputGamepadState state{};
        if (FAILED(m_input->GetCurrentReading(
                gi::GameInputKindGamepad, pad.device.Get(), reading.GetAddressOf())) ||
            !reading->GetGamepadState(&state))
            return {};

        gi::GameInputSystemButtons system_buttons = gi::GameInputSystemButtonNone;
        ComPtr<gi::IGameInputReading> buttons;
        if (SUCCEEDED(m_input->GetCurrentReading(
                gi::GameInputKindSystemButton, pad.device.Get(), buttons.GetAddressOf())) &&
            !buttons->GetSystemButtonState(&system_buttons))
            system_buttons = gi::GameInputSystemButtonNone;

        // Never publish an in-flight read under a previous connection's serial.
        if (m_pads.Primary().id != pad.id || !pad.device->IsConnected())
            return {};
        return ConvertGameInputGamepadState(pad.id,
                                            {static_cast<std::uint32_t>(state.buttons),
                                             static_cast<std::uint32_t>(system_buttons),
                                             state.leftTrigger,
                                             state.rightTrigger,
                                             state.leftThumbstickX,
                                             state.leftThumbstickY,
                                             state.rightThumbstickX,
                                             state.rightThumbstickY});
    }

private:
    static void CALLBACK OnDevice(gi::GameInputCallbackToken,
                                  void* context,
                                  gi::GameInputDeviceEvent event,
                                  gi::IGameInputDevice* device) {
        auto& pads = *static_cast<GameInputConnections<Device>*>(context);
        if (event == gi::GameInputDeviceEventConnected)
            pads.Connect(Device(device));
        else if (event == gi::GameInputDeviceEventDisconnected)
            pads.Disconnect(Device(device));
    }

    ComPtr<gi::IGameInput> m_input;
    GameInputConnections<Device> m_pads;
    gi::GameInputCallbackToken m_token = 0;
};
} // namespace

std::unique_ptr<IGamepadBackend> TryCreateGameInputGamepadBackend(std::string& failure) {
    auto backend = std::make_unique<GameInputGamepadBackend>();
    if (!backend->Initialize(failure))
        return nullptr;
    return backend;
}
#endif
} // namespace Luminumbra::Client::Input
