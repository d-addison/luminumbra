#pragma once
#include <string>
#include <vector>

namespace Luminumbra::Client::UI {
class ScreenStack {
public:
    struct Entry {
        std::string path, focus;
        bool operator==(const Entry&) const = default;
    };
    void Replace(std::string path) {
        if (!entries.empty())
            entries.pop_back();
        entries.push_back({std::move(path), {}});
    }
    void Push(std::string path, std::string focus) {
        if (!entries.empty()) {
            if (entries.back().path == path)
                return;
            entries.back().focus = std::move(focus);
        }
        entries.push_back({std::move(path), {}});
    }
    bool Pop() {
        if (entries.size() <= 1)
            return false;
        entries.pop_back();
        return true;
    }
    std::size_t Depth() const {
        return entries.size();
    }
    bool HasParent() const {
        return entries.size() > 1;
    }
    Entry Current() const {
        return entries.empty() ? Entry{} : entries.back();
    }

private:
    std::vector<Entry> entries;
};
} // namespace Luminumbra::Client::UI
