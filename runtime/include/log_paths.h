#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace LogPaths {
class Filter {
public:
    explicit Filter(bool windows) : windows_(windows) {}

    void AddHome(std::string path) {
        while (!path.empty() && Separator(path.back())) path.pop_back();
        const auto cut = path.find_last_of(windows_ ? "/\\" : "/");
        if (cut == std::string::npos) return;
        const std::string name = path.substr(cut + 1);
        Add(path, windows_ ? "%USERPROFILE%" : "~");
        Add("/" + name + "/", "/<user>/");
        if (windows_) {
            std::string escaped;
            for (char c : path) {
                if (Separator(c)) escaped += '\\';
                escaped += c;
            }
            Add(escaped, "%USERPROFILE%");
            Add("\\\\" + name + "\\\\", "\\\\<user>\\\\");
        }
    }

    // keep a possible path prefix across pipe reads
    std::string Read(std::string_view chunk, std::string& pending, bool end = false) const {
        pending.append(chunk);
        std::string result;
        size_t pos = 0;
        while (pos < pending.size()) {
            const std::string_view rest(pending.data() + pos, pending.size() - pos);
            bool matched = false;
            for (const auto& rule : rules_) {
                const size_t count = std::min(rest.size(), rule.path.size());
                if (!std::equal(rest.begin(), rest.begin() + count, rule.path.begin(),
                                [this](char a, char b) { return Fold(a) == b; })) continue;
                const bool home = rule.path.back() != '/';
                auto tail = rest.substr(count);
                const bool partial = count < rule.path.size();
                if (!end && (partial || (home && (tail.empty() || tail == ",")))) {
                    pending.erase(0, pos);
                    return result;
                }
                if (partial) continue;
                if (home && !tail.empty() && !Separator(tail.front())) {
                    // a comma can be punctuation or part of a sibling directory name
                    if (tail.front() == ',') tail.remove_prefix(1);
                    constexpr std::string_view delimiters = " \t\r\n\"':;)]}";
                    if (!tail.empty() && delimiters.find(tail.front()) == std::string_view::npos) continue;
                }
                result += rule.replacement;
                pos += count;
                matched = true;
                break;
            }
            if (!matched) result += pending[pos++];
        }
        pending.clear();
        return result;
    }

    std::string Clean(std::string_view text) const {
        std::string pending;
        return Read(text, pending, true);
    }

private:
    struct Rule { std::string path, replacement; };
    bool windows_;
    std::vector<Rule> rules_;

    bool Separator(char c) const { return c == '/' || (windows_ && c == '\\'); }
    char Fold(char c) const {
        if (Separator(c)) return '/';
        return windows_ && c >= 'A' && c <= 'Z' ? static_cast<char>(c + 'a' - 'A') : c;
    }
    void Add(std::string path, std::string replacement) {
        for (char& c : path) c = Fold(c);
        rules_.push_back({std::move(path), std::move(replacement)});
    }
};
} // namespace LogPaths
