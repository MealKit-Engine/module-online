// Achievements, stats and leaderboards, the part every backend shares: the local progress file and the platform-independent rules
// (docs/DECISIONS.md 2026-12-07). Backends only implement the platform* hooks.
#include "mealkit/online/Online.h"

#include "mealkit/core/Log.h"
#include "mealkit/core/TextFormat.h"
#include "mealkit/platform/Paths.h"

#include <algorithm>
#include <cstdlib>
#include <string_view>

namespace mealkit::online {
namespace {

constexpr text::Format kProgressFormat{"online-progress", 1};

// An id is one word: it is written to the progress file as one word and the platforms use plain ids
bool validName(const char* name) {
    if (!name || !*name) return false;
    for (const char* c = name; *c; ++c)
        if (static_cast<unsigned char>(*c) <= ' ') return false;
    return true;
}

bool parseInt(std::string_view text, i32& out) {
    const std::string copy(text);
    char* end = nullptr;
    const long v = std::strtol(copy.c_str(), &end, 10);
    if (copy.empty() || *end) return false;
    out = static_cast<i32>(v);
    return true;
}

} // namespace

void Service::setProgressFile(const std::string& path) {
    progress.file = path;
    progress.unlocked.clear();
    progress.stats.clear();
    progress.scores.clear();
    std::string source;
    if (path.empty() || !readTextFile(path, source)) return;

    size_t pos = 0;
    while (pos < source.size()) {
        size_t end = source.find('\n', pos);
        if (end == std::string::npos) end = source.size();
        const std::string_view line = text::trim(std::string_view(source).substr(pos, end - pos));
        pos = end + 1;
        if (line.empty() || line[0] == '#') continue;
        if (line[0] == '@') {
            u32 version = 1;
            text::readFormatLine(line, kProgressFormat, path, version);
            continue;
        }
        std::string_view rest;
        const std::string_view kind = text::firstWord(line, rest);
        std::vector<std::string_view> words;
        text::splitWords(rest, words);
        i32 value = 0;
        if (kind == "achievement" && words.size() == 1) progress.unlocked.insert(std::string(words[0]));
        else if (kind == "stat" && words.size() == 2 && parseInt(words[1], value)) progress.stats[std::string(words[0])] = value;
        else if (kind == "score" && words.size() == 2 && parseInt(words[1], value)) progress.scores[std::string(words[0])] = value;
        else MEALKIT_WARN("Online: ignored a line of %s: %.*s", path.c_str(), static_cast<int>(line.size()), line.data());
    }
}

void Service::saveProgress() const {
    if (progress.file.empty()) return;
    std::string out = "# MealKit online progress: achievements, stats and best scores kept on this PC (online::Service)\n";
    out += text::formatLine(kProgressFormat) + "\n";
    for (const std::string& id : progress.unlocked) out += "achievement " + id + "\n";
    for (const auto& [name, value] : progress.stats) out += "stat " + name + " " + std::to_string(value) + "\n";
    for (const auto& [name, value] : progress.scores) out += "score " + name + " " + std::to_string(value) + "\n";
    const std::string folder = parentDirectory(progress.file);
    if (!folder.empty()) createDirectories(folder);
    if (!writeTextFile(progress.file, out)) MEALKIT_WARN("Online: could not write %s", progress.file.c_str());
}

void Service::setProgressEnabled(bool enabled) { progress.enabled = enabled; }

bool Service::unlockAchievement(const char* id) {
    if (!progress.enabled) return false;
    if (!validName(id)) {
        MEALKIT_WARN("Online: invalid achievement id");
        return false;
    }
    if (!progress.unlocked.insert(id).second) return false;
    saveProgress();
    MEALKIT_INFO("Achievement unlocked: %s", id);
    if (available()) platformUnlock(id);
    return true;
}

bool Service::achievementUnlocked(const char* id) const { return id && progress.unlocked.count(id) != 0; }

void Service::syncAchievements() {
    if (!available()) return;
    for (const std::string& id : progress.unlocked) platformUnlock(id.c_str());
}

void Service::setStat(const char* name, i32 value) {
    if (!progress.enabled) return;
    if (!validName(name)) {
        MEALKIT_WARN("Online: invalid stat name");
        return;
    }
    const auto found = progress.stats.find(name);
    const i32 previous = found == progress.stats.end() ? 0 : found->second;
    if (found != progress.stats.end() && previous == value) return;
    progress.stats[name] = value;
    saveProgress();
    if (available()) platformSetStat(name, value, previous);
}

i32 Service::stat(const char* name) const {
    const auto found = name ? progress.stats.find(name) : progress.stats.end();
    return found == progress.stats.end() ? 0 : found->second;
}

void Service::submitScore(const char* board, i32 score) {
    if (!progress.enabled) return;
    if (!validName(board)) {
        MEALKIT_WARN("Online: invalid leaderboard name");
        return;
    }
    const auto found = progress.scores.find(board);
    if (found != progress.scores.end() && score <= found->second) return; // only a better score counts
    progress.scores[board] = score;
    saveProgress();
    if (available()) platformSubmitScore(board, score);
}

void Service::requestLeaderboard(const char* board, u32 count) {
    if (!validName(board) || count == 0) return;
    Leaderboard& out = progress.boards[board];
    out.entries.clear();
    out.ownRank = 0;
    out.ownScore = 0;
    if (available()) {
        out.state = LeaderboardState::Loading;
        platformLeaderboard(board, count, out);
        return;
    }
    // No platform: the board is this PC's best score
    const auto found = progress.scores.find(board);
    if (found != progress.scores.end()) {
        LeaderboardEntry e;
        e.rank = 1;
        e.score = found->second;
        out.entries.push_back(e);
        out.ownRank = 1;
        out.ownScore = found->second;
    }
    out.state = LeaderboardState::Ready;
}

const Leaderboard& Service::leaderboard(const char* board) const {
    static const Leaderboard none;
    const auto found = board ? progress.boards.find(board) : progress.boards.end();
    return found == progress.boards.end() ? none : found->second;
}

} // namespace mealkit::online
