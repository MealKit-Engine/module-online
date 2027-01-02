#pragma once

#include "mealkit/core/Types.h"
#include "mealkit/net/Transport.h"

#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

// Online services layer (docs/CODING_MODEL.md "Online features"): accounts, friend invites, lobbies, P2P relay transport.
// The game and the rest of the engine don't call platform SDKs directly; they only use this.
//
// One backend is chosen at build time (implementations in per-backend .cpp files, chosen by CMake):
//   Steam  game builds with third_party/steamworks/sdk (OnlineSteam.cpp). During development app ID 480 (Spacewar, steam_appid.txt)
//   EOS    game builds with third_party/eos/sdk + credentials.txt, of the project or the engine (OnlineEOS.cpp). EOS Connect login with device ID (no Epic account),
//          lobby id is a numeric code chosen by the host (lobby attribute MKCODE), user id is a 64-bit hash of the Product User ID string
//   None   builds without an SDK and Editor builds (OnlineNone.cpp). No lobbies; connecting uses net::UdpTransport (direct IP)
// Selected by CMake MEALKIT_ONLINE (Auto: Steam first). Console platform services (stage 5) are also added here as backends. Cloud saves (stage 1 "Saves") are added to this class in that item.
//
// Achievements, stats and leaderboards (docs/DECISIONS.md 2026-12-07): called from view/app code only, never from the simulation.
// Every call also works without a platform (None backend, or init() failed): unlocks, stats and best scores are kept in the progress file
// (setProgressFile) and the leaderboard is that one local score. With a platform they are forwarded to it as well.
// Names are ids without spaces: the achievement id / stat name / leaderboard name the platform knows (Steam API name, EOS achievement id,
// stat name and leaderboard id). EOS: a stat counts as a sum in the portal (changes are sent as the increase); a leaderboard board must be
// fed by a stat of the same name, aggregated as max.
//
// Platform SDKs are process-global, so only one Service is made per process. main creates it and passes it as an argument where needed.
namespace mealkit::online {

enum class Backend : u8 { None, Steam, EOS };

enum class LobbyState : u8 { None, Creating, Joining, InLobby, Failed };

enum class LeaderboardState : u8 { None, Loading, Ready, Failed };

enum class ReportReason : u8 { Harassment, Cheating, Name, Spam, Other }; // what players say, being offensive in chat or voice; an offensive name

struct LeaderboardEntry {
    u64 userId = 0;
    std::string name; // may be empty (EOS gives no names to every user)
    i32 rank = 0;     // 1 = best
    i32 score = 0;
};

// Higher scores rank better. Loaded by Service::requestLeaderboard; entries and ownRank change when the state becomes Ready.
struct Leaderboard {
    LeaderboardState state = LeaderboardState::None;
    std::vector<LeaderboardEntry> entries; // best first
    i32 ownRank = 0;                       // 0 = the local user has no score (EOS: also when outside the loaded entries)
    i32 ownScore = 0;
};

class Service {
public:
    Service();
    ~Service(); // shutdown()
    Service(const Service&) = delete;
    Service& operator=(const Service&) = delete;

    static Backend backend(); // backend included in this build
    static const char* backendName();

    // Logs into the backend: true when that is done. Steam answers at once (its client must be running). EOS needs the internet: this waits at
    // most maxWaitSeconds, then the login goes on in update() (again and again while there is no internet) and available() turns true later.
    // Always false for the None backend.
    bool init(f64 maxWaitSeconds = 15.0);
    void shutdown();
    void update();          // call every frame (processes callbacks)
    bool available() const; // logged in

    // Account
    u64 localUserId() const;
    std::string displayName() const;

    // Friends-only lobby. The host becomes the lockstep host, and participants connect via lobbyOwnerAddress().
    void createLobby(u32 maxMembers);
    void joinLobby(u64 lobbyId);
    void leaveLobby();
    // True when lobbyId() is a six-digit code people can tell each other and type (EOS). A Steam lobby is entered through an invite
    static bool lobbyCodes();
    bool hasInviteWindow() const; // inviteFriends() opens a window of the platform (Steam, also for an EOS lobby when Steam runs)
    void inviteFriends(); // invite window of the platform overlay (EOS: no friend list, so the lobby code is written to the log)
    LobbyState lobbyState() const;
    bool isLobbyOwner() const;
    u64 lobbyId() const;
    u32 lobbyMemberCount() const;
    net::Address lobbyOwnerAddress() const;
    // Transfers lobby ownership (owner only, host migration: matches the new owner chosen by the platform with the lockstep successor)
    void setLobbyOwner(u64 userId);

    // Tells the platform about a player of this lobby (EOS: the portal's player reports). text: what happened, up to 500 bytes. False when the platform
    // takes none (Steam has no such call, no backend) or doesn't know the player: keep the report yourself (game::Moderation does)
    bool reportPlayer(u64 userId, ReportReason reason, const std::string& text);

    // Lobby join request from accepting a friend invite. 0 if none.
    u64 takeJoinRequest();

    // Platform relay P2P transport (the platform handles NAT/firewalls). nullptr if unavailable.
    std::unique_ptr<net::Transport> createTransport();

    // ---- Achievements, stats and leaderboards (see the comment at the top)
    // File that keeps unlocks, stats and best scores between runs (loaded now). "" keeps them in memory only. Empty file = new player.
    void setProgressFile(const std::string& path);
    // false makes every call below do nothing (replays, rewind and shadow runs must not unlock or score)
    void setProgressEnabled(bool enabled);
    bool progressEnabled() const { return progress.enabled; }
    // Unlocks once: true only the first time (false again for an unlocked, unknown or invalid id, or while disabled)
    bool unlockAchievement(const char* id);
    bool achievementUnlocked(const char* id) const;
    // Sends the locally kept unlocks to the platform again, for unlocks made offline (MatchService calls it after the login)
    void syncAchievements();
    // Stats are 32-bit integers. Call it when the value changes (each call with a new value writes the progress file)
    void setStat(const char* name, i32 value);
    i32 stat(const char* name) const; // 0 if never set
    // Keeps the best score only (the platform is told only when the score improves)
    void submitScore(const char* board, i32 score);
    // Loads the first `count` entries and the own rank. Asynchronous with a platform: read leaderboard(board).state each frame
    void requestLeaderboard(const char* board, u32 count);
    const Leaderboard& leaderboard(const char* board) const; // empty (state None) if never requested

private:
    // Backend hooks (OnlineNone/Steam/EOS .cpp); the calls above store locally first and call these only when available()
    void platformUnlock(const char* id);
    void platformSetStat(const char* name, i32 value, i32 previous);
    void platformSubmitScore(const char* board, i32 score);
    void platformLeaderboard(const char* board, u32 count, Leaderboard& out); // fills out later, sets out.state

    void saveProgress() const;

    struct Progress {
        std::string file;
        bool enabled = true;
        std::set<std::string> unlocked;
        std::map<std::string, i32> stats;
        std::map<std::string, i32> scores; // best local score per board
        std::map<std::string, Leaderboard> boards;
    };

    struct Impl;
    Impl* m;
    Progress progress;
};

} // namespace mealkit::online
