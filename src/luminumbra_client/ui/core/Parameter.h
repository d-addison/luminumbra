#pragma once

#include <algorithm>
#include <charconv>
#include <cmath>
#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace Luminumbra::Client::UI {
// The default determines the storage type. Choices are stable strings, independent
// of translated captions and of the order in which a host renders the menu.
using Value = std::variant<bool, int, double, std::string>;
inline std::string Format(const Value& value) {
    if (const auto* text = std::get_if<std::string>(&value))
        return *text;
    if (const auto* flag = std::get_if<bool>(&value))
        return *flag ? "on" : "off";
    if (const auto* integer = std::get_if<int>(&value))
        return std::to_string(*integer);
    char buffer[64];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), std::get<double>(value));
    return {buffer, result.ptr};
}

struct Parameter {
    std::string id;
    std::string label;
    Value initial;
    double minimum = 0;
    double maximum = 1;
    double step = 0.01;
    std::string units;
    std::string tooltip;
    bool restart = false;
    std::vector<std::string> choices;
    std::string page;
    // What the player reads for each choice, in the same order. Empty shows the values.
    std::vector<std::string> choice_labels;

    Parameter(std::string key,
              std::string title,
              Value base,
              double low = 0,
              double high = 1,
              double increment = 0.01,
              std::string suffix = {},
              std::string help = {},
              bool requires_restart = false,
              std::vector<std::string> options = {})
        : id(std::move(key))
        , label(std::move(title))
        , initial(std::move(base))
        , minimum(low)
        , maximum(high)
        , step(increment)
        , units(std::move(suffix))
        , tooltip(help.empty() ? label : std::move(help))
        , restart(requires_restart)
        , choices(std::move(options)) {}

    Value Normalize(Value v) const {
        if (v.index() != initial.index())
            return initial;
        if (auto* f = std::get_if<double>(&v)) {
            if (!std::isfinite(*f))
                return initial;
            return std::clamp(*f, minimum, maximum);
        }
        if (auto* i = std::get_if<int>(&v))
            return std::clamp(*i, static_cast<int>(minimum), static_cast<int>(maximum));
        if (!choices.empty() &&
            std::find(choices.begin(), choices.end(), Format(v)) == choices.end())
            return initial;
        return v;
    }

    std::optional<Value> Parse(const std::string& text) const {
        if (!choices.empty() && std::find(choices.begin(), choices.end(), text) == choices.end())
            return {};
        if (std::holds_alternative<std::string>(initial))
            return text;
        if (std::holds_alternative<bool>(initial)) {
            if (text == "on" || text == "true")
                return true;
            if (text == "off" || text == "false")
                return false;
            return {};
        }
        const auto parse = [&](auto number) -> std::optional<Value> {
            const auto* end = text.data() + text.size();
            const auto result = std::from_chars(text.data(), end, number);
            if (result.ec != std::errc{} || result.ptr != end || !std::isfinite(number))
                return {};
            return Normalize(number);
        };
        return std::holds_alternative<int>(initial) ? parse(0) : parse(0.0);
    }
};

class Edits {
public:
    bool Set(const Parameter& parameter, Value& current, Value next, bool continuing = false) {
        if (next.index() != parameter.initial.index())
            return false;
        next = parameter.Normalize(std::move(next));
        if (next == current)
            return false;
        if (!continuing || changes.empty() || changes.back().first != parameter.id) {
            if (changes.size() == 128)
                changes.erase(changes.begin());
            changes.emplace_back(parameter.id, current);
        }
        current = std::move(next);
        return true;
    }
    bool Empty() const {
        return changes.empty();
    }
    template<class Restore>
    bool Undo(Restore restore) {
        if (Empty())
            return false;
        const auto change = std::move(changes.back());
        changes.pop_back();
        restore(change.first, change.second);
        return true;
    }

private:
    std::vector<std::pair<std::string, Value>> changes;
};
struct ParameterAccess {
    std::function<Value(const std::string&)> read;
    std::function<void(const std::string&, const Value&)> write;
    std::function<std::string(const std::string&)> unavailable;
};
} // namespace Luminumbra::Client::UI
