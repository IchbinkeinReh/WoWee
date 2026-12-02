#pragma once

#include <algorithm>
#include <initializer_list>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace wowee::addons {

/// The key bindings, kept per KEY as 12340 keeps them (0x00562ed0): each key
/// holds one command and its place among that command's keys (+0x1c, set by
/// 0x0055e7e0 as the number of keys the command already had). A command has
/// as many keys as are bound to it - GetBindingKey (0x0055e9b0) walks them by
/// that place (0x0055e750 n-th) - and a key leaving a command moves the keys
/// after it up one (0x0055f430).
///
/// Besides the keys, the commands this list has named: a command bound once
/// and then left without keys is still one of them, which is what a saved set
/// records as "COMMAND=," and what a Bindings.xml default must not bind over.
class BindingKeyMap {
public:
    BindingKeyMap() = default;
    /// command -> its keys in order; an empty list names the command only.
    BindingKeyMap(std::initializer_list<std::pair<std::string, std::vector<std::string>>> rows) {
        for (const auto& [command, keys] : rows) {
            addCommand(command);
            for (const std::string& key : keys) bind(key, command);
        }
    }

    /// The key to the command, or to nothing for "NONE" or an empty command, as
    /// 0x00562ed0 binds it: the key leaves whatever command held it first,
    /// since a key belongs to one command at a time, and joins the new one as
    /// its last key. A key already on that command keeps its place.
    void bind(const std::string& key, const std::string& command) {
        if (key.empty()) return;
        if (command.empty() || command == "NONE") {
            unbind(key);
            return;
        }
        if (const auto it = byKey_.find(key); it != byKey_.end() && it->second.command == command) return;
        unbind(key);
        const int place = static_cast<int>(keysOf(command).size());
        byKey_[key] = {command, place};
        known_.insert(command);
    }

    /// The key off its command; the command's later keys move up (0x0055f430).
    void unbind(const std::string& key) {
        const auto it = byKey_.find(key);
        if (it == byKey_.end()) return;
        const Entry gone = it->second;
        byKey_.erase(it);
        for (auto& [other, entry] : byKey_)
            if (entry.command == gone.command && entry.place > gone.place) --entry.place;
    }

    /// The key to the front of its command's keys.
    void putFirst(const std::string& key) {
        const auto it = byKey_.find(key);
        if (it == byKey_.end()) return;
        for (auto& [other, entry] : byKey_)
            if (entry.command == it->second.command && entry.place < it->second.place) ++entry.place;
        it->second.place = 0;
    }

    /// Every key off the command, which stays named.
    void clearCommand(const std::string& command) {
        for (auto it = byKey_.begin(); it != byKey_.end();)
            it = it->second.command == command ? byKey_.erase(it) : std::next(it);
        known_.insert(command);
    }

    void addCommand(const std::string& command) { known_.insert(command); }

    /// The command the key runs, empty when it is on none.
    std::string commandOf(const std::string& key) const {
        const auto it = byKey_.find(key);
        return it == byKey_.end() ? std::string() : it->second.command;
    }

    /// The command's keys in their places, as GetBindingKey answers them.
    std::vector<std::string> keysOf(const std::string& command) const {
        std::vector<std::pair<int, std::string>> found;
        for (const auto& [key, entry] : byKey_)
            if (entry.command == command) found.emplace_back(entry.place, key);
        std::sort(found.begin(), found.end());
        std::vector<std::string> out;
        out.reserve(found.size());
        for (auto& [place, key] : found) out.push_back(std::move(key));
        return out;
    }

    /// The command's first key, empty when it has none.
    std::string firstKeyOf(const std::string& command) const {
        const auto keys = keysOf(command);
        return keys.empty() ? std::string() : keys.front();
    }

    bool hasKey(const std::string& command, const std::string& key) const { return commandOf(key) == command; }
    bool knows(const std::string& command) const { return known_.count(command) != 0; }
    /// The commands named, in name order.
    const std::set<std::string>& commands() const { return known_; }
    /// Each bound key and its command, in key order.
    std::map<std::string, std::string> keyCommands() const {
        std::map<std::string, std::string> out;
        for (const auto& [key, entry] : byKey_) out[key] = entry.command;
        return out;
    }
    bool empty() const { return known_.empty(); }
    /// How many commands are named.
    size_t size() const { return known_.size(); }

    bool operator==(const BindingKeyMap& other) const {
        return known_ == other.known_ && byKey_ == other.byKey_;
    }

private:
    struct Entry {
        std::string command;
        int place = 0;
        bool operator==(const Entry& other) const { return command == other.command && place == other.place; }
    };
    std::map<std::string, Entry> byKey_;
    std::set<std::string> known_;
};

/// The key to the command, or to nothing for "NONE" or an empty command, as
/// 0x00562ed0 binds it (BindingKeyMap::bind).
inline void placeBindingKey(BindingKeyMap& keys, const std::string& key, const std::string& command) {
    keys.bind(key, command);
}

/// bindings-cache.wtf as the realm keeps it (account data 2), read the way
/// 0x005641c0 reads it: the defaults first (0x00562b80 copies the default set
/// over the one being loaded), then each "bind KEY COMMAND" line on top.
///
/// The original writes only the keys that differ from the defaults
/// (0x0055f1b0 skips the entries 0x00562ed0 marked as set from them), so the
/// text alone is never the whole list: a realm copy holding one rebound key
/// leaves every other key on its default.
inline BindingKeyMap bindingsFromCacheText(const BindingKeyMap& defaults, const std::string& text) {
    BindingKeyMap keys = defaults;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t start = line.find_first_not_of(" \t");
        if (start == std::string::npos || line.compare(start, 5, "bind ") != 0) continue;
        const size_t keyAt = start + 5;
        const size_t sp = line.find(' ', keyAt);
        if (sp == std::string::npos) continue;
        const std::string key = line.substr(keyAt, sp - keyAt);
        const std::string command = line.substr(sp + 1);
        if (key.empty()) continue;
        placeBindingKey(keys, key, command);
    }
    return keys;
}

/// The text 0x0055f1b0 writes for bindings-cache.wtf: the binding mode, then a
/// bind line for each key that does not hold its default - "NONE" for a
/// default key taken off its command - each ended by CRLF as the original
/// ends them. Nothing at all when every key holds its default: the mode line
/// goes out only ahead of the first bind line.
inline std::string bindingsCacheText(const BindingKeyMap& defaults, const BindingKeyMap& current) {
    const std::map<std::string, std::string> standard = defaults.keyCommands();
    const std::map<std::string, std::string> wanted = current.keyCommands();
    std::map<std::string, std::string> lines;
    for (const auto& [key, command] : wanted) {
        const auto it = standard.find(key);
        if (it == standard.end() || it->second != command) lines[key] = command;
    }
    for (const auto& [key, command] : standard) {
        (void)command;
        if (!wanted.count(key)) lines[key] = "NONE";
    }
    if (lines.empty()) return {};
    std::string out = "BINDINGMODE 0\r\n";
    for (const auto& [key, command] : lines) out += "bind " + key + " " + command + "\r\n";
    return out;
}

}  // namespace wowee::addons
