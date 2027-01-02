// Steam backend (compiled only in game builds with the Steamworks SDK, MEALKIT_STEAM=1).
#include "mealkit/online/Online.h"
#include "mealkit/online/Workshop.h"

#include "mealkit/core/Log.h"
#include "mealkit/platform/DynamicLibrary.h"

#include <cstring>
#include <filesystem>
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


// Steam is logged into once per process, by whoever asks first: the Service, or a Workshop call made before the Service exists (the mods are mounted
// before the window opens). The last one to let go shuts it down
int g_steamUsers = 0;
bool g_workshopHeld = false; // workshop calls keep the login until Service::shutdown / workshopShutdown

// Windows links the Steam DLL delay-loaded (engine/CMakeLists.txt), so a copy of the game without it still starts, without Steam.
// Nothing may call into Steam before this says yes: a delay-loaded call without the DLL ends the process
bool steamLibraryPresent() {
#ifdef MEALKIT_STEAM_DELAY_DLL
    static const bool present = [] {
        std::string error;
        if (loadLibrary(MEALKIT_STEAM_DELAY_DLL, error)) return true; // stays loaded: the delayed calls find it by name
        MEALKIT_WARN("Steam: %s is missing next to the exe, playing without Steam (%s)", MEALKIT_STEAM_DELAY_DLL, error.c_str());
        return false;
    }();
    return present;
#else
    return true;
#endif
}

bool acquireSteam() {
    if (!steamLibraryPresent()) return false;
    if (g_steamUsers == 0 && !SteamAPI_Init()) {
        MEALKIT_ERROR("Steam: SteamAPI_Init failed - is the Steam client running and steam_appid.txt next to the exe?");
        return false;
    }
    ++g_steamUsers;
    return true;
}

void releaseSteam() {
    if (g_steamUsers > 0 && --g_steamUsers == 0) SteamAPI_Shutdown();
}

// One upload at a time: CreateItem (new items only) then SubmitItemUpdate, answered through the Steam callbacks that Service::update runs
struct Publisher {
    WorkshopPublishResult result;
    WorkshopPublish what;
    std::filesystem::path stage;
    UGCUpdateHandle_t handle = k_UGCUpdateHandleInvalid;
    CCallResult<Publisher, CreateItemResult_t> created;
    CCallResult<Publisher, SubmitItemUpdateResult_t> submitted;

    void fail(const std::string& why) {
        result.state = WorkshopPublishState::Failed;
        result.error = why;
        MEALKIT_ERROR("Workshop: %s", why.c_str());
        clean();
    }
    void clean() {
        std::error_code ec;
        if (!stage.empty()) std::filesystem::remove_all(stage, ec);
        stage.clear();
    }
    void itemPage() { result.itemUrl = "https://steamcommunity.com/sharedfiles/filedetails/?id=" + std::to_string(result.id); }

    void onCreated(CreateItemResult_t* r, bool ioFailure) {
        if (ioFailure || r->m_eResult != k_EResultOK) {
            fail("Steam refused to create the item (result " + std::to_string(ioFailure ? -1 : static_cast<int>(r->m_eResult)) + ")");
            return;
        }
        result.id = r->m_nPublishedFileId;
        result.legalAgreement = r->m_bUserNeedsToAcceptWorkshopLegalAgreement;
        itemPage();
        startUpdate();
    }

    void startUpdate() {
        ISteamUGC* ugc = SteamUGC();
        handle = ugc->StartItemUpdate(SteamUtils()->GetAppID(), result.id);
        bool ok = handle != k_UGCUpdateHandleInvalid;
        if (ok && !what.title.empty()) ok = ugc->SetItemTitle(handle, what.title.c_str());
        if (ok && !what.description.empty()) ok = ugc->SetItemDescription(handle, what.description.c_str());
        if (ok)
            ok = ugc->SetItemVisibility(handle, what.visible ? k_ERemoteStoragePublishedFileVisibilityPublic
                                                              : k_ERemoteStoragePublishedFileVisibilityPrivate);
        if (ok) ok = ugc->SetItemContent(handle, stage.string().c_str());
        if (ok && !what.previewFile.empty()) ok = ugc->SetItemPreview(handle, what.previewFile.c_str());
        if (!ok) {
            fail("Steam did not accept the item's title, content or preview (item " + std::to_string(result.id) + ")");
            return;
        }
        submitted.Set(ugc->SubmitItemUpdate(handle, what.changeNote.empty() ? nullptr : what.changeNote.c_str()), this, &Publisher::onSubmitted);
    }

    void onSubmitted(SubmitItemUpdateResult_t* r, bool ioFailure) {
        result.legalAgreement = result.legalAgreement || (!ioFailure && r->m_bUserNeedsToAcceptWorkshopLegalAgreement);
        if (ioFailure || r->m_eResult != k_EResultOK) {
            fail("Steam did not take the upload (result " + std::to_string(ioFailure ? -1 : static_cast<int>(r->m_eResult)) + ", item " +
                 std::to_string(result.id) + ")");
            return;
        }
        result.id = r->m_nPublishedFileId;
        itemPage();
        result.state = WorkshopPublishState::Done;
        MEALKIT_INFO("Workshop: uploaded item %llu%s", static_cast<unsigned long long>(result.id),
                     result.legalAgreement ? " (the author must accept the Workshop terms before it is visible)" : "");
        clean();
    }
};

Publisher g_publisher;
} // namespace

struct Service::Impl {
    bool available = false;
    LobbyState state = LobbyState::None;
    CSteamID lobby;
    u64 pendingJoin = 0;

    CCallResult<Impl, LobbyCreated_t> created;
    CCallResult<Impl, LobbyEnter_t> entered;
    CCallbackManual<Impl, GameLobbyJoinRequested_t> joinRequested; // registered by init: the Steam DLL may be missing

    // The user's stats are loaded by SteamAPI_Init (this SDK has no RequestCurrentStats), so they can be set at once
    bool storeDirty = false; // StoreStats is called once per update, not per call
    std::vector<std::unique_ptr<BoardRequest>> requests;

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

bool Service::init(f64) {
    if (m->available) return true;
    if (!acquireSteam()) return false;
    m->joinRequested.Register(m, &Impl::onJoinRequested);
    SteamNetworkingUtils()->InitRelayNetworkAccess(); // prepares relay routes ahead of time to speed up the first connection
    m->available = true;
    MEALKIT_INFO("Steam: logged in as %s (app %u)", SteamFriends()->GetPersonaName(), SteamUtils()->GetAppID());
    return true;
}

void Service::shutdown() {
    if (!m->available) return;
    leaveLobby();
    m->joinRequested.Unregister();
    m->requests.clear(); // cancels what is still waiting for Steam
    if (m->storeDirty) SteamUserStats()->StoreStats();
    releaseSteam();
    workshopShutdown(); // the Workshop's own hold on the login ends with the one Service of the process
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

bool Service::lobbyCodes() { return false; }
bool Service::hasInviteWindow() const { return m->available; }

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

bool Service::reportPlayer(u64, ReportReason, const std::string&) { return false; } // Steamworks has no call for it: Steam's own report is on the person's profile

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

// ---- Workshop (online/Workshop.h)
namespace mealkit::online {

std::vector<WorkshopItem> workshopSubscribed() {
    std::vector<WorkshopItem> items;
    if (!g_workshopHeld) {
        if (!acquireSteam()) return items;
        g_workshopHeld = true;
    }
    ISteamUGC* ugc = SteamUGC();
    if (!ugc) return items;
    std::vector<PublishedFileId_t> ids(ugc->GetNumSubscribedItems());
    if (ids.empty()) return items;
    ids.resize(ugc->GetSubscribedItems(ids.data(), static_cast<uint32>(ids.size())));
    for (const PublishedFileId_t id : ids) {
        const uint32 state = ugc->GetItemState(id);
        WorkshopItem item;
        item.id = id;
        char folder[1024] = {};
        uint64 size = 0;
        uint32 stamp = 0;
        if ((state & k_EItemStateInstalled) && ugc->GetItemInstallInfo(id, &size, folder, sizeof folder, &stamp)) {
            item.folder = folder;
            item.state = (state & (k_EItemStateNeedsUpdate | k_EItemStateDownloading | k_EItemStateDownloadPending)) ? WorkshopState::NeedsUpdate
                                                                                                                         : WorkshopState::Installed;
        } else {
            item.state = WorkshopState::Downloading;
        }
        if (item.state != WorkshopState::Installed && !(state & (k_EItemStateDownloading | k_EItemStateDownloadPending))) ugc->DownloadItem(id, true);
        items.push_back(std::move(item));
    }
    return items;
}

bool workshopPublish(const WorkshopPublish& what, std::string& error) {
    namespace fs = std::filesystem;
    Publisher& p = g_publisher;
    if (p.result.state == WorkshopPublishState::Working) {
        error = "an upload is already running";
        return false;
    }
    std::error_code ec;
    if (what.packFile.empty() || !fs::is_regular_file(what.packFile, ec)) {
        error = "the pack " + what.packFile + " does not exist";
        return false;
    }
    if (!what.previewFile.empty() && !fs::is_regular_file(what.previewFile, ec)) {
        error = "the preview image " + what.previewFile + " does not exist";
        return false;
    }
    if (!g_workshopHeld) {
        if (!acquireSteam()) {
            error = "Steam is not available (run the Steam client)";
            return false;
        }
        g_workshopHeld = true;
    }
    // The item's folder holds only the pack and its info, so a stray file next to them is never uploaded
    p.created.Cancel();
    p.submitted.Cancel();
    p.result = {};
    p.what = {};
    p.handle = k_UGCUpdateHandleInvalid;
    p.stage = fs::temp_directory_path(ec) / "mealkit-workshop-stage";
    fs::remove_all(p.stage, ec);
    fs::create_directories(p.stage, ec);
    const fs::path pack(what.packFile);
    fs::copy_file(pack, p.stage / pack.filename(), fs::copy_options::overwrite_existing, ec);
    if (ec) {
        error = "could not copy the pack to " + p.stage.string() + ": " + ec.message();
        p.clean();
        return false;
    }
    const fs::path info = fs::path(what.packFile + ".info");
    if (fs::is_regular_file(info, ec)) fs::copy_file(info, p.stage / info.filename(), fs::copy_options::overwrite_existing, ec);
    p.what = what;
    p.result.id = what.updateId;
    p.result.state = WorkshopPublishState::Working;
    if (what.updateId) {
        p.itemPage();
        p.startUpdate();
    } else {
        p.created.Set(SteamUGC()->CreateItem(SteamUtils()->GetAppID(), k_EWorkshopFileTypeCommunity), &p, &Publisher::onCreated);
    }
    if (p.result.state == WorkshopPublishState::Failed) {
        error = p.result.error;
        return false;
    }
    return true;
}

const WorkshopPublishResult& workshopPublishResult() { return g_publisher.result; }

void workshopShutdown() {
    if (!g_workshopHeld) return;
    g_workshopHeld = false;
    g_publisher.created.Cancel(); // before the login ends: a call result outliving SteamAPI_Shutdown would unregister itself into nothing
    g_publisher.submitted.Cancel();
    g_publisher.clean();
    releaseSteam();
}

} // namespace mealkit::online
