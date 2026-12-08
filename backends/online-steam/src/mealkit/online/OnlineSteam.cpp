// Steam backend (compiled only in game builds with the Steamworks SDK, MEALKIT_STEAM=1).
#include "mealkit/online/Online.h"

#include "mealkit/core/Log.h"

#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#pragma warning(push, 0)
#include <steam/isteamnetworkingmessages.h>
#include <steam/isteamnetworkingutils.h>
#include <steam/steam_api.h>
#pragma warning(pop)

namespace mealkit::online {
namespace {

// Messages go through the Steam relay. All session requests are accepted; actual connection permission is checked by the lockstep session
// with the build/scene hash.
class SteamTransport final : public net::Transport {
public:
    SteamTransport() : m_sessionRequest(this, &SteamTransport::onSessionRequest) {}

    ~SteamTransport() override {
        for (SteamNetworkingMessage_t* msg : m_pending) msg->Release();
    }

    bool send(const net::Address& to, const void* data, u32 size) override {
        if (!to.userId) return false;
        SteamNetworkingIdentity identity;
        identity.SetSteamID64(to.userId);
        const EResult r = SteamNetworkingMessages()->SendMessageToUser(
            identity, data, size,
            k_nSteamNetworkingSend_UnreliableNoNagle | k_nSteamNetworkingSend_AutoRestartBrokenSession, 0);
        return r == k_EResultOK;
    }

    i32 receive(net::Address& from, void* buffer, u32 capacity) override {
        if (m_pending.empty()) {
            SteamNetworkingMessage_t* messages[64];
            const int count = SteamNetworkingMessages()->ReceiveMessagesOnChannel(0, messages, 64);
            for (int i = 0; i < count; ++i) m_pending.push_back(messages[i]);
        }
        if (m_pending.empty()) return -1;
        SteamNetworkingMessage_t* msg = m_pending.front();
        m_pending.pop_front();
        const u32 size = static_cast<u32>(msg->m_cbSize) < capacity ? static_cast<u32>(msg->m_cbSize) : capacity;
        std::memcpy(buffer, msg->m_pData, size);
        from = {};
        from.userId = msg->m_identityPeer.GetSteamID64();
        msg->Release();
        return static_cast<i32>(size);
    }

private:
    void onSessionRequest(SteamNetworkingMessagesSessionRequest_t* request) {
        SteamNetworkingMessages()->AcceptSessionWithUser(request->m_identityRemote);
    }

    CCallback<SteamTransport, SteamNetworkingMessagesSessionRequest_t> m_sessionRequest;
    std::deque<SteamNetworkingMessage_t*> m_pending;
};

// One leaderboard operation: find the board, then upload a score or download the top entries and the own entry.
// Lives in Service::Impl::requests until done (cancelled by shutdown).
class BoardRequest {
public:
    BoardRequest(std::string board, Leaderboard* out, u32 count, bool upload, i32 score)
        : m_board(std::move(board)), m_out(out), m_count(count), m_upload(upload), m_score(score) {}

    void start() {
        m_find.Set(SteamUserStats()->FindOrCreateLeaderboard(m_board.c_str(), k_ELeaderboardSortMethodDescending,
                                                              k_ELeaderboardDisplayTypeNumeric),
                   this, &BoardRequest::onFound);
    }
    bool done() const { return m_done; }

private:
    void fail() {
        MEALKIT_WARN("Steam: leaderboard %s failed", m_board.c_str());
        if (m_out) m_out->state = LeaderboardState::Failed;
        m_done = true;
    }

    void onFound(LeaderboardFindResult_t* r, bool ioFailure) {
        if (ioFailure || !r->m_bLeaderboardFound) return fail();
        m_handle = r->m_hSteamLeaderboard;
        if (m_upload) {
            m_uploaded.Set(SteamUserStats()->UploadLeaderboardScore(m_handle, k_ELeaderboardUploadScoreMethodKeepBest,
                                                                     m_score, nullptr, 0),
                           this, &BoardRequest::onUploaded);
        } else {
            m_top.Set(SteamUserStats()->DownloadLeaderboardEntries(m_handle, k_ELeaderboardDataRequestGlobal, 1,
                                                                    static_cast<int>(m_count)),
                      this, &BoardRequest::onTop);
        }
    }

    void onUploaded(LeaderboardScoreUploaded_t* r, bool ioFailure) {
        if (ioFailure || !r->m_bSuccess) MEALKIT_WARN("Steam: could not upload a score to %s", m_board.c_str());
        m_done = true;
    }

    void onTop(LeaderboardScoresDownloaded_t* r, bool ioFailure) {
        if (ioFailure) return fail();
        m_out->entries.clear();
        for (int i = 0; i < r->m_cEntryCount; ++i) {
            LeaderboardEntry_t e;
            if (!SteamUserStats()->GetDownloadedLeaderboardEntry(r->m_hSteamLeaderboardEntries, i, &e, nullptr, 0)) continue;
            LeaderboardEntry entry;
            entry.userId = e.m_steamIDUser.ConvertToUint64();
            entry.name = SteamFriends()->GetFriendPersonaName(e.m_steamIDUser);
            entry.rank = e.m_nGlobalRank;
            entry.score = e.m_nScore;
            m_out->entries.push_back(entry);
        }
        // The own entry: the range 0..0 around the user is just that entry (none if the user has no score)
        m_own.Set(SteamUserStats()->DownloadLeaderboardEntries(m_handle, k_ELeaderboardDataRequestGlobalAroundUser, 0, 0), this,
                  &BoardRequest::onOwn);
    }

    void onOwn(LeaderboardScoresDownloaded_t* r, bool ioFailure) {
        if (ioFailure) return fail();
        m_out->ownRank = 0;
        m_out->ownScore = 0;
        LeaderboardEntry_t e;
        if (r->m_cEntryCount > 0 &&
            SteamUserStats()->GetDownloadedLeaderboardEntry(r->m_hSteamLeaderboardEntries, 0, &e, nullptr, 0)) {
            m_out->ownRank = e.m_nGlobalRank;
            m_out->ownScore = e.m_nScore;
        }
        m_out->state = LeaderboardState::Ready;
        m_done = true;
    }

    std::string m_board;
    Leaderboard* m_out;
    u32 m_count;
    bool m_upload;
    i32 m_score;
    SteamLeaderboard_t m_handle = 0;
    bool m_done = false;
    CCallResult<BoardRequest, LeaderboardFindResult_t> m_find;
    CCallResult<BoardRequest, LeaderboardScoreUploaded_t> m_uploaded;
    CCallResult<BoardRequest, LeaderboardScoresDownloaded_t> m_top;
    CCallResult<BoardRequest, LeaderboardScoresDownloaded_t> m_own;
};

} // namespace

struct Service::Impl {
    bool available = false;
    LobbyState state = LobbyState::None;
    CSteamID lobby;
    u64 pendingJoin = 0;

    CCallResult<Impl, LobbyCreated_t> created;
    CCallResult<Impl, LobbyEnter_t> entered;
    CCallback<Impl, GameLobbyJoinRequested_t> joinRequested;

    // The user's stats are loaded by SteamAPI_Init (this SDK has no RequestCurrentStats), so they can be set at once
    bool storeDirty = false; // StoreStats is called once per update, not per call
    std::vector<std::unique_ptr<BoardRequest>> requests;

    Impl() : joinRequested(this, &Impl::onJoinRequested) {}

    void add(std::unique_ptr<BoardRequest> request) {
        requests.push_back(std::move(request));
        requests.back()->start();
    }

    void onCreated(LobbyCreated_t* result, bool ioFailure) {
        if (ioFailure || result->m_eResult != k_EResultOK) {
            MEALKIT_ERROR("Steam: could not create a lobby (result %d)",
                          ioFailure ? -1 : static_cast<int>(result->m_eResult));
            state = LobbyState::Failed;
            return;
        }
        lobby = CSteamID(result->m_ulSteamIDLobby);
        SteamMatchmaking()->SetLobbyData(lobby, "engine", "mealkit");
        state = LobbyState::InLobby;
        MEALKIT_INFO("Steam: lobby %llu created", static_cast<unsigned long long>(result->m_ulSteamIDLobby));
    }

    void onEntered(LobbyEnter_t* result, bool ioFailure) {
        if (ioFailure || result->m_EChatRoomEnterResponse != k_EChatRoomEnterResponseSuccess) {
            MEALKIT_ERROR("Steam: could not join the lobby");
            state = LobbyState::Failed;
            return;
        }
        lobby = CSteamID(result->m_ulSteamIDLobby);
        state = LobbyState::InLobby;
        MEALKIT_INFO("Steam: joined lobby %llu", static_cast<unsigned long long>(result->m_ulSteamIDLobby));
    }

    void onJoinRequested(GameLobbyJoinRequested_t* request) { pendingJoin = request->m_steamIDLobby.ConvertToUint64(); }

    u64 owner() const {
        return state == LobbyState::InLobby ? SteamMatchmaking()->GetLobbyOwner(lobby).ConvertToUint64() : 0;
    }
};

Service::Service() : m(new Impl()) {}
Service::~Service() {
    shutdown();
    delete m;
}

Backend Service::backend() { return Backend::Steam; }
const char* Service::backendName() { return "Steam"; }

bool Service::init() {
    if (m->available) return true;
    if (!SteamAPI_Init()) {
        MEALKIT_ERROR("Steam: SteamAPI_Init failed - is the Steam client running and steam_appid.txt next to the exe?");
        return false;
    }
    SteamNetworkingUtils()->InitRelayNetworkAccess(); // prepares relay routes ahead of time to speed up the first connection
    m->available = true;
    MEALKIT_INFO("Steam: logged in as %s (app %u)", SteamFriends()->GetPersonaName(), SteamUtils()->GetAppID());
    return true;
}

void Service::shutdown() {
    if (!m->available) return;
    leaveLobby();
    m->requests.clear(); // cancels what is still waiting for Steam
    if (m->storeDirty) SteamUserStats()->StoreStats();
    SteamAPI_Shutdown();
    m->available = false;
    m->storeDirty = false;
}

void Service::update() {
    if (!m->available) return;
    SteamAPI_RunCallbacks();
    if (m->storeDirty) {
        SteamUserStats()->StoreStats();
        m->storeDirty = false;
    }
    for (size_t i = 0; i < m->requests.size();) {
        if (m->requests[i]->done()) m->requests.erase(m->requests.begin() + static_cast<std::ptrdiff_t>(i));
        else ++i;
    }
}

bool Service::available() const { return m->available; }
u64 Service::localUserId() const { return m->available ? SteamUser()->GetSteamID().ConvertToUint64() : 0; }
std::string Service::displayName() const { return m->available ? SteamFriends()->GetPersonaName() : std::string(); }

void Service::createLobby(u32 maxMembers) {
    if (!m->available) {
        m->state = LobbyState::Failed;
        return;
    }
    m->state = LobbyState::Creating;
    m->created.Set(SteamMatchmaking()->CreateLobby(k_ELobbyTypeFriendsOnly, static_cast<int>(maxMembers)), m,
                   &Impl::onCreated);
}

void Service::joinLobby(u64 lobbyId) {
    if (!m->available) {
        m->state = LobbyState::Failed;
        return;
    }
    m->state = LobbyState::Joining;
    m->entered.Set(SteamMatchmaking()->JoinLobby(CSteamID(static_cast<uint64>(lobbyId))), m, &Impl::onEntered);
}

void Service::leaveLobby() {
    if (m->available && m->state == LobbyState::InLobby) SteamMatchmaking()->LeaveLobby(m->lobby);
    m->state = LobbyState::None;
}

void Service::inviteFriends() {
    if (m->available && m->state == LobbyState::InLobby) SteamFriends()->ActivateGameOverlayInviteDialog(m->lobby);
}

LobbyState Service::lobbyState() const { return m->state; }
bool Service::isLobbyOwner() const { return m->state == LobbyState::InLobby && m->owner() == localUserId(); }
u64 Service::lobbyId() const { return m->state == LobbyState::InLobby ? m->lobby.ConvertToUint64() : 0; }
u32 Service::lobbyMemberCount() const {
    return m->state == LobbyState::InLobby ? static_cast<u32>(SteamMatchmaking()->GetNumLobbyMembers(m->lobby)) : 0;
}
net::Address Service::lobbyOwnerAddress() const {
    net::Address address;
    address.userId = m->owner();
    return address;
}

void Service::setLobbyOwner(u64 userId) {
    if (!isLobbyOwner() || userId == 0 || userId == localUserId()) return;
    if (SteamMatchmaking()->SetLobbyOwner(m->lobby, CSteamID(static_cast<uint64>(userId))))
        MEALKIT_INFO("Steam lobby owner -> %llu (host migration)", static_cast<unsigned long long>(userId));
}

u64 Service::takeJoinRequest() {
    const u64 id = m->pendingJoin;
    m->pendingJoin = 0;
    return id;
}

std::unique_ptr<net::Transport> Service::createTransport() {
    if (!m->available) return nullptr;
    return std::make_unique<SteamTransport>();
}

void Service::platformUnlock(const char* id) {
    SteamUserStats()->SetAchievement(id);
    m->storeDirty = true;
}

void Service::platformSetStat(const char* name, i32 value, i32) {
    SteamUserStats()->SetStat(name, static_cast<int32>(value));
    m->storeDirty = true;
}

void Service::platformSubmitScore(const char* board, i32 score) {
    m->add(std::make_unique<BoardRequest>(board, nullptr, 0, true, score));
}

void Service::platformLeaderboard(const char* board, u32 count, Leaderboard& out) {
    m->add(std::make_unique<BoardRequest>(board, &out, count, false, 0));
}

} // namespace mealkit::online
