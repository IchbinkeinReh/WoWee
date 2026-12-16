// The ctest fixture's two ends (cmake/test_user_paths.cmake):
//
//   wowee_user_paths_guard setup <record> <roots separated by |>
//   wowee_user_paths_guard check <record> <roots separated by |>
//
// setup records every file under the player's folders - size and last-write
// time, as test_user_paths.hpp does for a test started by hand; check records
// them again and fails, naming each file added, removed or changed. Nothing
// under the roots is ever written.
//
// Not a cmake -P loop: a player's folder can hold an extracted game (200k
// files), which cmake took minutes to stat, and a file name with an unmatched
// '[' (there is one in the 3.3.5a data) splits a CMake list in the wrong place.

#include "test_user_paths.hpp"

#include <cstdio>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace {

using Record = std::map<std::string, std::pair<std::uintmax_t, std::int64_t>>;

std::vector<wowee::test::fs::path> splitRoots(const std::string& bar) {
    std::vector<wowee::test::fs::path> roots;
    size_t start = 0;
    while (start <= bar.size()) {
        const size_t end = bar.find('|', start);
        const std::string one = bar.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!one.empty()) roots.emplace_back(one);
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return roots;
}

// One "size<TAB>time<TAB>path" line a file: the path last, so a path may hold
// anything but a newline.
bool writeRecord(const std::string& file, const Record& rec) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    for (const auto& [path, info] : rec) out << info.first << '\t' << info.second << '\t' << path << '\n';
    return static_cast<bool>(out);
}

bool readRecord(const std::string& file, Record& rec) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        const size_t a = line.find('\t');
        const size_t b = a == std::string::npos ? a : line.find('\t', a + 1);
        if (b == std::string::npos) continue;
        rec[line.substr(b + 1)] = {std::stoull(line.substr(0, a)), std::stoll(line.substr(a + 1, b - a - 1))};
    }
    return true;
}

}  // namespace

int main(int argc, char* argv[]) {
    if (argc != 4 || (std::string(argv[1]) != "setup" && std::string(argv[1]) != "check")) {
        std::fprintf(stderr, "usage: %s setup|check <record> <roots separated by |>\n", argv[0]);
        return 2;
    }
    const std::string mode = argv[1];
    const std::string recordFile = argv[2];
    const Record now = wowee::test::snapshotUserRoots(splitRoots(argv[3]));

    if (mode == "setup") {
        if (!writeRecord(recordFile, now)) {
            std::fprintf(stderr, "could not write %s\n", recordFile.c_str());
            return 1;
        }
        std::printf("recorded %zu files of the player's wowee folders\n", now.size());
        return 0;
    }

    Record before;
    if (!readRecord(recordFile, before)) {
        std::fprintf(stderr, "no record of the player's folders from before the run (%s)\n", recordFile.c_str());
        return 1;
    }
    std::vector<std::string> changed;
    for (const auto& [path, info] : now) {
        auto it = before.find(path);
        if (it == before.end() || it->second != info) changed.push_back("  written: " + path);
    }
    for (const auto& [path, info] : before) {
        if (now.find(path) == now.end()) changed.push_back("  before the run: " + path);
    }
    if (!changed.empty()) {
        std::fprintf(stderr,
                     "A test changed the player's own wowee folders (a client the player "
                     "ran meanwhile would do the same - then run again):\n");
        for (const std::string& c : changed) std::fprintf(stderr, "%s\n", c.c_str());
        return 1;
    }
    std::printf("player's wowee folders untouched (%zu files)\n", now.size());
    return 0;
}
