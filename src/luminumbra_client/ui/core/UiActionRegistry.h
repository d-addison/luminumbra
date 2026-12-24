#pragma once

#include <any>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace Luminumbra::Client::UI {

// The signature is part of the key. Names are copied on registration, so a
// document or plugin need not retain the strings it supplied.
template<class Callback>
struct ActionKey {
    std::string_view name;
};

struct ButtonEvent {
    std::string screen;
    std::string element;
    std::string value;
};

// Markup can only invoke this signature, never an arbitrary host callback.
using ButtonCallback = std::function<void(const ButtonEvent&)>;

// Owned by one UI host. Lookups take a snapshot so a handler can replace or
// remove itself during dispatch. Worker requests also get their own copy.
class UiActionRegistry {
public:
    template<class Callback>
    bool Register(ActionKey<Callback> key, std::type_identity_t<Callback> callback) {
        if (key.name.empty() || !callback)
            return false;
        return m_actions.try_emplace(std::string(key.name), Share(std::move(callback))).second;
    }

    template<class Callback>
    Callback Find(ActionKey<Callback> key) const {
        const auto it = m_actions.find(key.name);
        if (it != m_actions.end()) {
            if (const auto* callback = std::any_cast<Callback>(&it->second))
                return *callback;
        }
        return {};
    }

    template<class Callback>
    bool Remove(ActionKey<Callback> key) {
        const auto it = m_actions.find(key.name);
        if (it == m_actions.end() || !std::any_cast<Callback>(&it->second))
            return false;
        m_actions.erase(it);
        return true;
    }

    template<class Callback>
    bool Set(ActionKey<Callback> key, std::type_identity_t<Callback> callback) {
        if (!callback)
            return Remove(key);
        const auto it = m_actions.find(key.name);
        if (it == m_actions.end())
            return Register(key, std::move(callback));
        auto* existing = std::any_cast<Callback>(&it->second);
        if (!existing)
            return false;
        *existing = Share(std::move(callback));
        return true;
    }

    template<class... Params, class... Args>
    bool Dispatch(ActionKey<std::function<void(Params...)>> key, Args&&... args) const {
        const auto callback = Find(key);
        if (!callback)
            return false;
        callback(std::forward<Args>(args)...);
        return true;
    }

    void Clear() {
        m_actions.clear();
    }

private:
    // Copies of the dispatch handle retain one callable, including mutable state.
    template<class Result, class... Args>
    static std::function<Result(Args...)> Share(std::function<Result(Args...)> callback) {
        return [handler = std::make_shared<decltype(callback)>(std::move(callback))](
                   Args... args) -> Result {
            return (*handler)(std::forward<Args>(args)...);
        };
    }

    std::map<std::string, std::any, std::less<>> m_actions;
};

} // namespace Luminumbra::Client::UI
