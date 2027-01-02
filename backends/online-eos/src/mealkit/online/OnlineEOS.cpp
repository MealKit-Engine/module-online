// EOS backend (game builds with the EOS SDK and credentials.txt in third_party/eos of the project or the engine, MEALKIT_EOS=1).
// Login is EOS Connect (no Epic account). Builds that also have the Steam SDK (MEALKIT_EOS_STEAM=1) log in with a Steam web API ticket and
// friend invites carry the lobby code through the Steam overlay (+connect_lobby <code>). Without Steam or without a Steam ID provider in the portal, device ID.
// One OS user has one device ID, so two processes on the same PC become the same user (two-player tests need two PCs).
#include "mealkit/online/Online.h"

#include "mealkit/core/Log.h"
#include "mealkit/platform/System.h"

#include "EosCredentials.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <thread>
#include <unordered_map>

#pragma warning(push, 0)
#include <eos_achievements.h>
#include <eos_connect.h>
#include <eos_leaderboards.h>
#include <eos_lobby.h>
#include <eos_logging.h>
#include <eos_p2p.h>
#include <eos_reports.h>
#include <eos_sdk.h>
#include <eos_stats.h>
#if MEALKIT_EOS_STEAM
#include <steam/steam_api.h>
#endif
#pragma warning(pop)

namespace mealkit::online {
namespace {

constexpr const char* kSocketName = "mealkit";
constexpr const char* kCodeKey = "MKCODE";  // lobby attribute: numeric code chosen by the host (lobbyId of joinLobby)
constexpr const char* kBucket = "mealkit";
constexpr f64 kTicketTimeoutSeconds = 15.0;  // Steam web API ticket; after that the device ID
constexpr f64 kRetrySeconds = 30.0;          // after a failed login (no internet), doubled each time up to kMaxRetrySeconds
constexpr f64 kMaxRetrySeconds = 300.0;
constexpr f64 kOwnerTimeoutSeconds = 10.0;   // a joined lobby whose owner the SDK doesn't know yet
constexpr const char* kSteamIdentity = "epiconlineservices"; // identity of the Steam web API ticket EOS accepts
constexpr const char* kConnectPrefix = "+connect_lobby ";     // Steam invite string (GameOptions reads the same argument)

// Product User ID string → 64 bits (FNV-1a). Lockstep only handles u64 addresses; the real id is looked up in Impl's table
u64 hashUserId(EOS_ProductUserId id) {
    if (!id) return 0;
    char text[EOS_PRODUCTUSERID_MAX_LENGTH + 1] = {};
    int32_t length = sizeof(text);
    if (EOS_ProductUserId_ToString(id, text, &length) != EOS_EResult::EOS_Success) return 0;
    u64 h = 1469598103934665603ull;
    for (const char* c = text; *c; ++c) h = (h ^ static_cast<u8>(*c)) * 1099511628211ull;
    return h ? h : 1;
}

f64 nowSeconds() {
    return std::chrono::duration<f64>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

EOS_P2P_SocketId socketId() {
    EOS_P2P_SocketId s = {};
    s.ApiVersion = EOS_P2P_SOCKETID_API_LATEST;
    std::memcpy(s.SocketName, kSocketName, std::strlen(kSocketName)); // the rest is 0
    return s;
}

void EOS_CALL onLog(const EOS_LogMessage* message) {
    // An error saying the device ID already exists is the normal path (login accepts EOS_DuplicateNotAllowed as is)
    if (std::strstr(message->Message, "DeviceId access credentials already exist")) return;
    if (message->Level <= EOS_ELogLevel::EOS_LOG_Error) MEALKIT_ERROR("EOS %s: %s", message->Category, message->Message);
    else if (message->Level <= EOS_ELogLevel::EOS_LOG_Warning) MEALKIT_WARN("EOS %s: %s", message->Category, message->Message);
}

} // namespace

struct Service::Impl {
    EOS_HPlatform platform = nullptr;
    EOS_HConnect connect = nullptr;
    EOS_HLobby lobbies = nullptr;
    EOS_HP2P p2p = nullptr;
    EOS_HAchievements achievements = nullptr;
    EOS_HStats stats = nullptr;
    EOS_HLeaderboards leaderboards = nullptr;
    EOS_ProductUserId localUser = nullptr;
    bool initialized = false; // EOS_Initialize (once per process)
    bool available = false;
    // Login runs while the game does (tick): the game starts without waiting, and a PC that comes online later still gets in.
    // A login lasts about an hour, so it is renewed before it ends; available stays true meanwhile
    bool loginBusy = false;   // an attempt is on its way
    bool deviceLogin = false; // Steam login failed, so device ID was used
    bool ticketWait = false;  // waiting for the Steam web API ticket
    f64 ticketSince = 0;
    f64 retryAt = 0;          // next attempt (0: none needed)
    f64 retryDelay = kRetrySeconds;
    EOS_NotificationId authExpiration = EOS_INVALID_NOTIFICATIONID;
    EOS_NotificationId loginStatus = EOS_INVALID_NOTIFICATIONID;
    std::string name;

    LobbyState state = LobbyState::None;
    std::string lobby; // EOS lobby id
    u64 code = 0;      // numeric code chosen by the host
    u64 owner = 0;
    u32 members = 0;
    u64 pendingJoin = 0;
    f64 joinedAt = 0;  // entered a lobby whose owner isn't known yet (state is still Joining)
    u32 request = 0;   // counts createLobby/joinLobby/leaveLobby: an answer to an older one is thrown away
    EOS_NotificationId connectionRequest = EOS_INVALID_NOTIFICATIONID;

    std::unordered_map<u64, EOS_ProductUserId> users; // hash → Product User ID (from lobby members and received packets)

#if MEALKIT_EOS_STEAM
    bool steam = false; // SteamAPI_Init succeeded
    bool ticketDone = false;
    HAuthTicket ticket = k_HAuthTicketInvalid;
    std::string ticketHex;
    CCallback<Impl, GetTicketForWebApiResponse_t> ticketResponse;
    CCallback<Impl, GameRichPresenceJoinRequested_t> richJoin;

    Impl() : ticketResponse(this, &Impl::onTicket), richJoin(this, &Impl::onRichJoin) {}

    void onTicket(GetTicketForWebApiResponse_t* r) {
        if (r->m_hAuthTicket != ticket) return;
        if (r->m_eResult == k_EResultOK) {
            static const char hex[] = "0123456789ABCDEF";
            ticketHex.clear();
            for (int i = 0; i < r->m_cubTicket; ++i) {
                ticketHex += hex[r->m_rgubTicket[i] >> 4];
                ticketHex += hex[r->m_rgubTicket[i] & 15];
            }
        } else {
            MEALKIT_WARN("EOS: no Steam web API ticket (result %d)", static_cast<int>(r->m_eResult));
        }
        ticketDone = true;
    }

    // Accepting a Steam friend invite (when the game is already running. If not running, Steam launches it with a +connect_lobby argument)
    void onRichJoin(GameRichPresenceJoinRequested_t* r) {
        const size_t prefix = std::strlen(kConnectPrefix);
        if (std::strncmp(r->m_rgchConnect, kConnectPrefix, prefix) == 0)
            pendingJoin = std::strtoull(r->m_rgchConnect + prefix, nullptr, 10);
    }

    // So [Join Game] in the friends list comes to this lobby
    void setPresence() {
        if (!steam) return;
        if (state == LobbyState::InLobby) {
            const std::string connectString = kConnectPrefix + std::to_string(code);
            SteamFriends()->SetRichPresence("connect", connectString.c_str());
        } else {
            SteamFriends()->SetRichPresence("connect", nullptr);
        }
    }
#else
    void setPresence() {}
#endif

    u64 remember(EOS_ProductUserId id) {
        const u64 h = hashUserId(id);
        if (h) users[h] = id;
        return h;
    }
    EOS_ProductUserId find(u64 h) const {
        const auto it = users.find(h);
        return it == users.end() ? nullptr : it->second;
    }

    // ClientData of the lobby calls. The player may have left again before the answer comes
    struct Request {
        Impl* self;
        u32 id;
        EOS_HLobbySearch search = nullptr; // released with it
        ~Request() {
            if (search) EOS_LobbySearch_Release(search);
        }
        bool current() const { return id == self->request; }
    };
    Request* newRequest() { return new Request{this, request}; }

    void leave(const char* id) {
        EOS_Lobby_LeaveLobbyOptions o = {};
        o.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
        o.LocalUserId = localUser;
        o.LobbyId = id;
        EOS_Lobby_LeaveLobby(lobbies, &o, nullptr, [](const EOS_Lobby_LeaveLobbyCallbackInfo*) {});
    }

    void failLobby() {
        if (!lobby.empty()) leave(lobby.c_str());
        lobby.clear();
        joinedAt = 0;
        state = LobbyState::Failed;
    }

    // Rereads lobby owner/members from the SDK's local copy (every frame, no network)
    void refreshLobby() {
        owner = 0;
        members = 0;
        if (state != LobbyState::InLobby && joinedAt == 0) return;
        EOS_Lobby_CopyLobbyDetailsHandleOptions o = {};
        o.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
        o.LobbyId = lobby.c_str();
        o.LocalUserId = localUser;
        EOS_HLobbyDetails details = nullptr;
        if (EOS_Lobby_CopyLobbyDetailsHandle(lobbies, &o, &details) != EOS_EResult::EOS_Success) return;
        EOS_LobbyDetails_GetLobbyOwnerOptions ownerOptions = {};
        ownerOptions.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
        owner = remember(EOS_LobbyDetails_GetLobbyOwner(details, &ownerOptions));
        EOS_LobbyDetails_GetMemberCountOptions countOptions = {};
        countOptions.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
        members = EOS_LobbyDetails_GetMemberCount(details, &countOptions);
        for (u32 i = 0; i < members; ++i) {
            EOS_LobbyDetails_GetMemberByIndexOptions member = {};
            member.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERBYINDEX_API_LATEST;
            member.MemberIndex = i;
            remember(EOS_LobbyDetails_GetMemberByIndex(details, &member));
        }
        EOS_LobbyDetails_Release(details);
    }

    // Inside the joined lobby once its owner is known: the lockstep session connects to them
    void settleLobby() {
        if (joinedAt == 0) return;
        refreshLobby();
        if (owner) {
            joinedAt = 0;
            state = LobbyState::InLobby;
            setPresence();
            MEALKIT_INFO("EOS: joined lobby %llu (%u members)", static_cast<unsigned long long>(code), members);
        } else if (nowSeconds() - joinedAt > kOwnerTimeoutSeconds) {
            MEALKIT_ERROR("EOS: lobby %llu has no owner", static_cast<unsigned long long>(code));
            failLobby();
        }
    }

    // --- Login: create device ID (keep if it exists) → Connect login → create user the first time ---
    void login() {
        EOS_Connect_CreateDeviceIdOptions o = {};
        o.ApiVersion = EOS_CONNECT_CREATEDEVICEID_API_LATEST;
#ifdef _WIN32
        o.DeviceModel = "PC Windows";
#else
        o.DeviceModel = "PC Linux";
#endif
        EOS_Connect_CreateDeviceId(connect, &o, this, [](const EOS_Connect_CreateDeviceIdCallbackInfo* info) {
            Impl* self = static_cast<Impl*>(info->ClientData);
            if (info->ResultCode != EOS_EResult::EOS_Success && info->ResultCode != EOS_EResult::EOS_DuplicateNotAllowed) {
                if (self->localUser) return self->renewalFailed(info->ResultCode);
                MEALKIT_ERROR("EOS: could not create a device id (%s)", EOS_EResult_ToString(info->ResultCode));
                self->loginEnded();
                return;
            }
            self->connectLogin(EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN, nullptr);
        });
    }

    void deviceIdLogin() {
        deviceLogin = true;
        login();
    }

    // First login, another try, or the renewal. Renewing keeps the kind of account: another one would be another user
    void beginLogin() {
        loginBusy = true;
        retryAt = 0;
#if MEALKIT_EOS_STEAM
        if (!steam) steam = SteamAPI_Init();
        if (steam && !(localUser && deviceLogin)) {
            name = SteamFriends()->GetPersonaName();
            if (ticket != k_HAuthTicketInvalid) SteamUser()->CancelAuthTicket(ticket);
            ticketDone = false;
            ticketHex.clear();
            ticket = SteamUser()->GetAuthTicketForWebApi(kSteamIdentity);
            ticketWait = true;
            ticketSince = nowSeconds();
            deviceLogin = false;
            return;
        }
        if (!steam) MEALKIT_WARN("EOS: SteamAPI_Init failed (is Steam running?) - logging in with the device id");
#endif
        deviceIdLogin();
    }

    void loginEnded() {
        loginBusy = false;
        if (localUser) return;
        retryAt = nowSeconds() + retryDelay;
        retryDelay = std::min(retryDelay * 2, kMaxRetrySeconds);
    }

    void loginSucceeded(EOS_ProductUserId user) {
        localUser = user;
        remember(user);
        loginEnded();
        retryDelay = kRetrySeconds;
        if (!available) listen();
        available = true;
    }

    // The renewal failed: still logged in until the old one ends, so try again soon
    void renewalFailed(EOS_EResult result) {
        MEALKIT_WARN("EOS: could not renew the login (%s), trying again", EOS_EResult_ToString(result));
        loginBusy = false;
        retryAt = nowSeconds() + kRetrySeconds;
    }

    // After the first login: incoming connections, and the two events that ask for a new login
    void listen() {
        const EOS_P2P_SocketId socket = socketId();
        EOS_P2P_AddNotifyPeerConnectionRequestOptions n = {};
        n.ApiVersion = EOS_P2P_ADDNOTIFYPEERCONNECTIONREQUEST_API_LATEST;
        n.LocalUserId = localUser;
        n.SocketId = &socket;
        connectionRequest = EOS_P2P_AddNotifyPeerConnectionRequest(
            p2p, &n, this, [](const EOS_P2P_OnIncomingConnectionRequestInfo* info) {
                Impl* self = static_cast<Impl*>(info->ClientData);
                self->remember(info->RemoteUserId);
                EOS_P2P_AcceptConnectionOptions a = {};
                a.ApiVersion = EOS_P2P_ACCEPTCONNECTION_API_LATEST;
                a.LocalUserId = info->LocalUserId;
                a.RemoteUserId = info->RemoteUserId;
                a.SocketId = info->SocketId;
                EOS_P2P_AcceptConnection(self->p2p, &a);
            });
        EOS_Connect_AddNotifyAuthExpirationOptions e = {};
        e.ApiVersion = EOS_CONNECT_ADDNOTIFYAUTHEXPIRATION_API_LATEST;
        authExpiration = EOS_Connect_AddNotifyAuthExpiration(connect, &e, this, [](const EOS_Connect_AuthExpirationCallbackInfo* info) {
            static_cast<Impl*>(info->ClientData)->renew();
        });
        EOS_Connect_AddNotifyLoginStatusChangedOptions s = {};
        s.ApiVersion = EOS_CONNECT_ADDNOTIFYLOGINSTATUSCHANGED_API_LATEST;
        loginStatus = EOS_Connect_AddNotifyLoginStatusChanged(connect, &s, this, [](const EOS_Connect_LoginStatusChangedCallbackInfo* info) {
            if (info->CurrentStatus == EOS_ELoginStatus::EOS_LS_NotLoggedIn) static_cast<Impl*>(info->ClientData)->renew(); // the PC slept through it
        });
        MEALKIT_INFO("EOS: logged in with %s as %s (user %llu)", deviceLogin ? "the device id" : "Steam", name.c_str(),
                     static_cast<unsigned long long>(hashUserId(localUser)));
    }

    void renew() {
        if (!loginBusy) beginLogin();
    }

    void tick() {
        EOS_Platform_Tick(platform);
#if MEALKIT_EOS_STEAM
        if (steam) SteamAPI_RunCallbacks();
        if (ticketWait && (ticketDone || nowSeconds() - ticketSince > kTicketTimeoutSeconds)) {
            ticketWait = false;
            if (!ticketHex.empty()) connectLogin(EOS_EExternalCredentialType::EOS_ECT_STEAM_SESSION_TICKET, ticketHex.c_str());
            else if (localUser) renewalFailed(EOS_EResult::EOS_TimedOut);
            else deviceIdLogin();
        }
#endif
        if (!loginBusy && retryAt != 0 && nowSeconds() >= retryAt) beginLogin();
    }

    void connectLogin(EOS_EExternalCredentialType type, const char* token) {
        EOS_Connect_Credentials credentials = {};
        credentials.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
        credentials.Type = type;
        credentials.Token = token;
        EOS_Connect_UserLoginInfo info = {};
        info.ApiVersion = EOS_CONNECT_USERLOGININFO_API_LATEST;
        info.DisplayName = name.c_str(); // only used for device ID login (Steam uses the Steam name)
        EOS_Connect_LoginOptions o = {};
        o.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
        o.Credentials = &credentials;
        o.UserLoginInfo = type == EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN ? &info : nullptr;
        EOS_Connect_Login(connect, &o, this, [](const EOS_Connect_LoginCallbackInfo* result) {
            Impl* self = static_cast<Impl*>(result->ClientData);
            if (result->ResultCode == EOS_EResult::EOS_Success) {
                self->loginSucceeded(result->LocalUserId);
            } else if (self->localUser) {
                self->renewalFailed(result->ResultCode);
            } else if (result->ResultCode == EOS_EResult::EOS_InvalidUser && result->ContinuanceToken) {
                EOS_Connect_CreateUserOptions c = {};
                c.ApiVersion = EOS_CONNECT_CREATEUSER_API_LATEST;
                c.ContinuanceToken = result->ContinuanceToken;
                EOS_Connect_CreateUser(self->connect, &c, self, [](const EOS_Connect_CreateUserCallbackInfo* created) {
                    Impl* s = static_cast<Impl*>(created->ClientData);
                    if (created->ResultCode == EOS_EResult::EOS_Success) return s->loginSucceeded(created->LocalUserId);
                    MEALKIT_ERROR("EOS: could not create the user (%s)", EOS_EResult_ToString(created->ResultCode));
                    s->loginEnded();
                });
            } else if (!self->deviceLogin) { // Steam login failed: Steam isn't in the portal's Identity Providers or the ticket is wrong
                MEALKIT_WARN("EOS: Steam login failed (%s) - add Steam under Identity Providers in the Epic developer "
                             "portal. Using the device id instead",
                             EOS_EResult_ToString(result->ResultCode));
                self->deviceIdLogin();
            } else {
                MEALKIT_ERROR("EOS: Connect login failed (%s)", EOS_EResult_ToString(result->ResultCode));
                self->loginEnded();
            }
        });
    }

    // --- Lobby ---
    void setCodeAttribute() {
        EOS_Lobby_UpdateLobbyModificationOptions o = {};
        o.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
        o.LocalUserId = localUser;
        o.LobbyId = lobby.c_str();
        EOS_HLobbyModification modification = nullptr;
        if (EOS_Lobby_UpdateLobbyModification(lobbies, &o, &modification) != EOS_EResult::EOS_Success) {
            failLobby();
            return;
        }
        EOS_Lobby_AttributeData data = {};
        data.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
        data.Key = kCodeKey;
        data.Value.AsInt64 = static_cast<int64_t>(code);
        data.ValueType = EOS_EAttributeType::EOS_AT_INT64;
        EOS_LobbyModification_AddAttributeOptions a = {};
        a.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
        a.Attribute = &data;
        a.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
        EOS_LobbyModification_AddAttribute(modification, &a);
        EOS_Lobby_UpdateLobbyOptions u = {};
        u.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
        u.LobbyModificationHandle = modification;
        EOS_Lobby_UpdateLobby(lobbies, &u, newRequest(), [](const EOS_Lobby_UpdateLobbyCallbackInfo* info) {
            const std::unique_ptr<Request> r(static_cast<Request*>(info->ClientData));
            Impl* self = r->self;
            if (!r->current()) return; // leaveLobby already left it
            if (info->ResultCode != EOS_EResult::EOS_Success) {
                MEALKIT_ERROR("EOS: could not set the lobby code (%s)", EOS_EResult_ToString(info->ResultCode));
                self->failLobby();
                return;
            }
            self->state = LobbyState::InLobby;
            self->refreshLobby();
            self->setPresence();
            MEALKIT_INFO("EOS: lobby created - lobby code %llu (others join with --steam-join %llu)",
                         static_cast<unsigned long long>(self->code), static_cast<unsigned long long>(self->code));
        });
        EOS_LobbyModification_Release(modification);
    }

    void joinFound(EOS_EResult result, EOS_HLobbySearch search) {
        EOS_LobbySearch_GetSearchResultCountOptions countOptions = {};
        countOptions.ApiVersion = EOS_LOBBYSEARCH_GETSEARCHRESULTCOUNT_API_LATEST;
        if (result != EOS_EResult::EOS_Success || EOS_LobbySearch_GetSearchResultCount(search, &countOptions) == 0) {
            if (result == EOS_EResult::EOS_Success || result == EOS_EResult::EOS_NotFound) MEALKIT_ERROR("EOS: no lobby with code %llu", static_cast<unsigned long long>(code));
            else MEALKIT_ERROR("EOS: could not search for lobby %llu (%s)", static_cast<unsigned long long>(code), EOS_EResult_ToString(result));
            state = LobbyState::Failed;
            return;
        }
        EOS_LobbySearch_CopySearchResultByIndexOptions c = {};
        c.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
        c.LobbyIndex = 0;
        EOS_HLobbyDetails details = nullptr;
        if (EOS_LobbySearch_CopySearchResultByIndex(search, &c, &details) != EOS_EResult::EOS_Success) {
            state = LobbyState::Failed;
            return;
        }
        EOS_Lobby_JoinLobbyOptions j = {};
        j.ApiVersion = EOS_LOBBY_JOINLOBBY_API_LATEST;
        j.LobbyDetailsHandle = details;
        j.LocalUserId = localUser;
        j.bPresenceEnabled = EOS_FALSE;
        EOS_Lobby_JoinLobby(lobbies, &j, newRequest(), [](const EOS_Lobby_JoinLobbyCallbackInfo* joined) {
            const std::unique_ptr<Request> r(static_cast<Request*>(joined->ClientData));
            Impl* self = r->self;
            if (!r->current()) { // the player gave up meanwhile
                if (joined->ResultCode == EOS_EResult::EOS_Success) self->leave(joined->LobbyId);
                return;
            }
            if (joined->ResultCode != EOS_EResult::EOS_Success) {
                MEALKIT_ERROR("EOS: could not join the lobby (%s)", EOS_EResult_ToString(joined->ResultCode));
                self->state = LobbyState::Failed;
                return;
            }
            self->lobby = joined->LobbyId;
            self->joinedAt = nowSeconds();
            self->settleLobby();
        });
        EOS_LobbyDetails_Release(details);
    }

    class Transport; // EOS P2P transport (below)
};

// EOS P2P (NAT traversal, Epic relay if that fails). All connection requests are accepted; actual connection permission is checked by the lockstep session
class Service::Impl::Transport final : public net::Transport {
public:
    explicit Transport(Impl* m) : m_impl(m) {}

    bool send(const net::Address& to, const void* data, u32 size) override {
        const EOS_ProductUserId remote = m_impl->find(to.userId);
        if (!remote || size > EOS_P2P_MAX_PACKET_SIZE) return false;
        const EOS_P2P_SocketId socket = socketId();
        EOS_P2P_SendPacketOptions o = {};
        o.ApiVersion = EOS_P2P_SENDPACKET_API_LATEST;
        o.LocalUserId = m_impl->localUser;
        o.RemoteUserId = remote;
        o.SocketId = &socket;
        o.Channel = 0;
        o.DataLengthBytes = size;
        o.Data = data;
        o.bAllowDelayedDelivery = EOS_TRUE; // don't drop the first packets while the connection is opening
        o.Reliability = EOS_EPacketReliability::EOS_PR_UnreliableUnordered;
        return EOS_P2P_SendPacket(m_impl->p2p, &o) == EOS_EResult::EOS_Success;
    }

    i32 receive(net::Address& from, void* buffer, u32 capacity) override {
        EOS_P2P_ReceivePacketOptions o = {};
        o.ApiVersion = EOS_P2P_RECEIVEPACKET_API_LATEST;
        o.LocalUserId = m_impl->localUser;
        o.MaxDataSizeBytes = capacity;
        EOS_ProductUserId peer = nullptr;
        EOS_P2P_SocketId socket = {};
        u8 channel = 0;
        uint32_t written = 0;
        if (EOS_P2P_ReceivePacket(m_impl->p2p, &o, &peer, &socket, &channel, buffer, &written) != EOS_EResult::EOS_Success)
            return -1;
        from = {};
        from.userId = m_impl->remember(peer);
        return static_cast<i32>(written);
    }

private:
    Impl* m_impl;
};

Service::Service() : m(new Impl()) {}
Service::~Service() {
    shutdown();
    delete m;
}

Backend Service::backend() { return Backend::EOS; }
const char* Service::backendName() { return "EOS"; }

bool Service::init(f64 maxWaitSeconds) {
    if (m->available) return true;
    if (!m->initialized) {
        EOS_InitializeOptions o = {};
        o.ApiVersion = EOS_INITIALIZE_API_LATEST;
        o.ProductName = "MealKit";
        o.ProductVersion = "1";
        const EOS_EResult r = EOS_Initialize(&o);
        if (r != EOS_EResult::EOS_Success && r != EOS_EResult::EOS_AlreadyConfigured) {
            MEALKIT_ERROR("EOS: EOS_Initialize failed (%s)", EOS_EResult_ToString(r));
            return false;
        }
        EOS_Logging_SetCallback(&onLog);
        EOS_Logging_SetLogLevel(EOS_ELogCategory::EOS_LC_ALL_CATEGORIES, EOS_ELogLevel::EOS_LOG_Warning);
        m->initialized = true;
    }
    if (!m->platform) {
        EOS_Platform_Options p = {};
        p.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
        p.ProductId = MEALKIT_EOS_PRODUCT_ID;
        p.SandboxId = MEALKIT_EOS_SANDBOX_ID;
        p.DeploymentId = MEALKIT_EOS_DEPLOYMENT_ID;
        p.ClientCredentials.ClientId = MEALKIT_EOS_CLIENT_ID;
        p.ClientCredentials.ClientSecret = MEALKIT_EOS_CLIENT_SECRET;
        p.Flags = EOS_PF_DISABLE_OVERLAY; // no Epic account/overlay
        m->platform = EOS_Platform_Create(&p);
        if (!m->platform) {
            MEALKIT_ERROR("EOS: EOS_Platform_Create failed - check third_party/eos/credentials.txt");
            return false;
        }
        m->connect = EOS_Platform_GetConnectInterface(m->platform);
        m->lobbies = EOS_Platform_GetLobbyInterface(m->platform);
        m->p2p = EOS_Platform_GetP2PInterface(m->platform);
        m->achievements = EOS_Platform_GetAchievementsInterface(m->platform);
        m->stats = EOS_Platform_GetStatsInterface(m->platform);
        m->leaderboards = EOS_Platform_GetLeaderboardsInterface(m->platform);
        m->name = userName();
        if (m->name.empty()) m->name = "Player";
        m->beginLogin();
    }

    // Usually under 1 second. Without internet it goes on in update()
    const f64 start = nowSeconds();
    while (!m->available && m->retryAt == 0 && nowSeconds() - start < maxWaitSeconds) {
        m->tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!m->available && maxWaitSeconds > 0) MEALKIT_WARN("EOS: not logged in yet (no internet?), trying on");
    return m->available;
}

void Service::shutdown() {
    if (m->platform) {
        leaveLobby();
        if (m->authExpiration != EOS_INVALID_NOTIFICATIONID) EOS_Connect_RemoveNotifyAuthExpiration(m->connect, m->authExpiration);
        if (m->loginStatus != EOS_INVALID_NOTIFICATIONID) EOS_Connect_RemoveNotifyLoginStatusChanged(m->connect, m->loginStatus);
        m->authExpiration = m->loginStatus = EOS_INVALID_NOTIFICATIONID;
        if (m->connectionRequest != EOS_INVALID_NOTIFICATIONID)
            EOS_P2P_RemoveNotifyPeerConnectionRequest(m->p2p, m->connectionRequest);
        m->connectionRequest = EOS_INVALID_NOTIFICATIONID;
        for (int i = 0; i < 20; ++i) EOS_Platform_Tick(m->platform); // sends the leave lobby request
        EOS_Platform_Release(m->platform);
        m->platform = nullptr;
    }
    m->available = m->loginBusy = m->ticketWait = false;
    m->retryAt = 0;
    m->localUser = nullptr;
    m->users.clear();
#if MEALKIT_EOS_STEAM
    if (m->steam) {
        if (m->ticket != k_HAuthTicketInvalid) SteamUser()->CancelAuthTicket(m->ticket);
        m->ticket = k_HAuthTicketInvalid;
        SteamFriends()->ClearRichPresence();
        SteamAPI_Shutdown();
        m->steam = false;
    }
#endif
    if (m->initialized) {
        EOS_Shutdown();
        m->initialized = false; // after EOS_Shutdown it can't be reinitialized in this process
    }
}

void Service::update() {
    if (!m->platform) return;
    m->tick();
    m->settleLobby();
    m->refreshLobby();
}

bool Service::available() const { return m->available; }
u64 Service::localUserId() const { return m->available ? hashUserId(m->localUser) : 0; }
std::string Service::displayName() const { return m->available ? m->name : std::string(); }

void Service::createLobby(u32 maxMembers) {
    if (!m->available) {
        m->state = LobbyState::Failed;
        return;
    }
    ++m->request;
    m->state = LobbyState::Creating;
    std::random_device device; // lobby code only (unrelated to the simulation)
    m->code = 100000 + (static_cast<u64>(device()) % 900000); // six digits a person can read out
    EOS_Lobby_CreateLobbyOptions o = {};
    o.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    o.LocalUserId = m->localUser;
    o.MaxLobbyMembers = maxMembers;
    o.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED; // must be visible in searches to be found by code
    o.bPresenceEnabled = EOS_FALSE;
    o.bAllowInvites = EOS_TRUE;
    o.BucketId = kBucket;
    EOS_Lobby_CreateLobby(m->lobbies, &o, m->newRequest(), [](const EOS_Lobby_CreateLobbyCallbackInfo* info) {
        const std::unique_ptr<Impl::Request> r(static_cast<Impl::Request*>(info->ClientData));
        Impl* self = r->self;
        if (!r->current()) { // the player gave up meanwhile
            if (info->ResultCode == EOS_EResult::EOS_Success) self->leave(info->LobbyId);
            return;
        }
        if (info->ResultCode != EOS_EResult::EOS_Success) {
            MEALKIT_ERROR("EOS: could not create a lobby (%s)", EOS_EResult_ToString(info->ResultCode));
            self->state = LobbyState::Failed;
            return;
        }
        self->lobby = info->LobbyId;
        self->setCodeAttribute();
    });
}

void Service::joinLobby(u64 lobbyId) {
    if (!m->available || lobbyId == 0) {
        m->state = LobbyState::Failed;
        return;
    }
    ++m->request;
    m->state = LobbyState::Joining;
    m->code = lobbyId;
    EOS_Lobby_CreateLobbySearchOptions o = {};
    o.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    o.MaxResults = 1;
    EOS_HLobbySearch search = nullptr;
    if (EOS_Lobby_CreateLobbySearch(m->lobbies, &o, &search) != EOS_EResult::EOS_Success) {
        m->state = LobbyState::Failed;
        return;
    }
    EOS_Lobby_AttributeData data = {};
    data.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    data.Key = kCodeKey;
    data.Value.AsInt64 = static_cast<int64_t>(lobbyId);
    data.ValueType = EOS_EAttributeType::EOS_AT_INT64;
    EOS_LobbySearch_SetParameterOptions p = {};
    p.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
    p.Parameter = &data;
    p.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
    EOS_LobbySearch_SetParameter(search, &p);
    EOS_LobbySearch_FindOptions f = {};
    f.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    f.LocalUserId = m->localUser;
    Impl::Request* request = m->newRequest();
    request->search = search;
    EOS_LobbySearch_Find(search, &f, request, [](const EOS_LobbySearch_FindCallbackInfo* info) {
        const std::unique_ptr<Impl::Request> r(static_cast<Impl::Request*>(info->ClientData));
        if (r->current()) r->self->joinFound(info->ResultCode, r->search);
    });
}

void Service::leaveLobby() {
    ++m->request;
    if (m->available && !m->lobby.empty()) m->leave(m->lobby.c_str());
    m->joinedAt = 0;
    m->state = LobbyState::None;
    m->setPresence();
    m->lobby.clear();
    m->owner = 0;
    m->members = 0;
}

bool Service::lobbyCodes() { return true; }

bool Service::hasInviteWindow() const {
#if MEALKIT_EOS_STEAM
    return m->available && m->steam;
#else
    return false;
#endif
}

void Service::inviteFriends() {
#if MEALKIT_EOS_STEAM
    if (m->available && m->state == LobbyState::InLobby && m->steam) {
        const std::string connectString = kConnectPrefix + std::to_string(m->code);
        SteamFriends()->ActivateGameOverlayInviteDialogConnectString(connectString.c_str());
    }
#endif
    if (m->available && m->state == LobbyState::InLobby)
        MEALKIT_INFO("EOS: lobby code %llu - share it, others join with --steam-join %llu",
                     static_cast<unsigned long long>(m->code), static_cast<unsigned long long>(m->code));
}

LobbyState Service::lobbyState() const { return m->state; }
bool Service::isLobbyOwner() const { return m->state == LobbyState::InLobby && m->owner && m->owner == localUserId(); }
u64 Service::lobbyId() const { return m->state == LobbyState::InLobby ? m->code : 0; }
u32 Service::lobbyMemberCount() const { return m->members; }
net::Address Service::lobbyOwnerAddress() const {
    net::Address address;
    address.userId = m->owner;
    return address;
}

void Service::setLobbyOwner(u64 userId) {
    if (!isLobbyOwner() || userId == 0 || userId == localUserId()) return;
    const EOS_ProductUserId target = m->find(userId);
    if (!target) return;
    EOS_Lobby_PromoteMemberOptions o = {};
    o.ApiVersion = EOS_LOBBY_PROMOTEMEMBER_API_LATEST;
    o.LobbyId = m->lobby.c_str();
    o.LocalUserId = m->localUser;
    o.TargetUserId = target;
    EOS_Lobby_PromoteMember(m->lobbies, &o, nullptr, [](const EOS_Lobby_PromoteMemberCallbackInfo* info) {
        if (info->ResultCode != EOS_EResult::EOS_Success)
            MEALKIT_WARN("EOS: lobby owner change failed (%s)", EOS_EResult_ToString(info->ResultCode));
    });
    MEALKIT_INFO("EOS lobby owner -> %llu (host migration)", static_cast<unsigned long long>(userId));
}

// Seen in the portal under Player Reports. The policy there has to allow the Reports feature
bool Service::reportPlayer(u64 userId, ReportReason reason, const std::string& text) {
    const EOS_ProductUserId target = m->find(userId);
    const EOS_HReports reports = m->available && target ? EOS_Platform_GetReportsInterface(m->platform) : nullptr;
    if (!reports || target == m->localUser) return false;
    static constexpr EOS_EPlayerReportsCategory kCategories[] = {
        EOS_EPlayerReportsCategory::EOS_PRC_VerbalAbuse, EOS_EPlayerReportsCategory::EOS_PRC_Cheating, EOS_EPlayerReportsCategory::EOS_PRC_OffensiveProfile,
        EOS_EPlayerReportsCategory::EOS_PRC_Spamming, EOS_EPlayerReportsCategory::EOS_PRC_Other};
    std::string message = text;
    if (message.size() > 500) { // the SDK takes 512; not in the middle of a character
        size_t end = 500;
        while (end > 0 && (static_cast<u8>(message[end]) & 0xC0) == 0x80) --end;
        message.resize(end);
    }
    EOS_Reports_SendPlayerBehaviorReportOptions o = {};
    o.ApiVersion = EOS_REPORTS_SENDPLAYERBEHAVIORREPORT_API_LATEST;
    o.ReporterUserId = m->localUser;
    o.ReportedUserId = target;
    o.Category = kCategories[std::min<size_t>(static_cast<size_t>(reason), std::size(kCategories) - 1)];
    o.Message = message.c_str();
    EOS_Reports_SendPlayerBehaviorReport(reports, &o, nullptr, [](const auto* info) {
        if (info->ResultCode != EOS_EResult::EOS_Success) MEALKIT_WARN("EOS: could not send a player report (%s)", EOS_EResult_ToString(info->ResultCode));
    });
    return true;
}

u64 Service::takeJoinRequest() {
    const u64 id = m->pendingJoin;
    m->pendingJoin = 0;
    return id;
}

std::unique_ptr<net::Transport> Service::createTransport() {
    if (!m->available) return nullptr;
    return std::make_unique<Impl::Transport>(m);
}

void Service::platformUnlock(const char* id) {
    if (!m->localUser) return;
    const char* ids[] = {id}; // EOS copies the ids during the call
    EOS_Achievements_UnlockAchievementsOptions o = {};
    o.ApiVersion = EOS_ACHIEVEMENTS_UNLOCKACHIEVEMENTS_API_LATEST;
    o.UserId = m->localUser;
    o.AchievementIds = ids;
    o.AchievementsCount = 1;
    EOS_Achievements_UnlockAchievements(m->achievements, &o, nullptr,
                                        [](const EOS_Achievements_OnUnlockAchievementsCompleteCallbackInfo* info) {
                                            if (info->ResultCode != EOS_EResult::EOS_Success)
                                                MEALKIT_WARN("EOS: could not unlock an achievement (%s)",
                                                             EOS_EResult_ToString(info->ResultCode));
                                        });
}

namespace {
void ingestStat(EOS_HStats stats, EOS_ProductUserId user, const char* name, i32 amount) {
    EOS_Stats_IngestData data = {};
    data.ApiVersion = EOS_STATS_INGESTDATA_API_LATEST;
    data.StatName = name;
    data.IngestAmount = amount;
    EOS_Stats_IngestStatOptions o = {};
    o.ApiVersion = EOS_STATS_INGESTSTAT_API_LATEST;
    o.LocalUserId = user;
    o.TargetUserId = user;
    o.Stats = &data;
    o.StatsCount = 1;
    EOS_Stats_IngestStat(stats, &o, nullptr, [](const EOS_Stats_IngestStatCompleteCallbackInfo* info) {
        if (info->ResultCode != EOS_EResult::EOS_Success)
            MEALKIT_WARN("EOS: could not send a stat (%s)", EOS_EResult_ToString(info->ResultCode));
    });
}
} // namespace

// EOS stats are summed in the portal, so only the increase is sent (a decrease can't be expressed and stays local)
void Service::platformSetStat(const char* name, i32 value, i32 previous) {
    if (!m->localUser) return;
    if (value > previous) ingestStat(m->stats, m->localUser, name, value - previous);
}

// The board is fed by the stat of the same name (portal: aggregation max)
void Service::platformSubmitScore(const char* board, i32 score) {
    if (!m->localUser) return;
    ingestStat(m->stats, m->localUser, board, score);
}

void Service::platformLeaderboard(const char* board, u32 count, Leaderboard& out) {
    struct Query {
        Leaderboard* out;
        u32 count;
        EOS_HLeaderboards handle;
        EOS_ProductUserId user;
    };
    EOS_Leaderboards_QueryLeaderboardRanksOptions o = {};
    o.ApiVersion = EOS_LEADERBOARDS_QUERYLEADERBOARDRANKS_API_LATEST;
    o.LeaderboardId = board;
    o.LocalUserId = m->localUser;
    EOS_Leaderboards_QueryLeaderboardRanks(
        m->leaderboards, &o, new Query{&out, count, m->leaderboards, m->localUser},
        [](const EOS_Leaderboards_OnQueryLeaderboardRanksCompleteCallbackInfo* info) {
            const std::unique_ptr<Query> q(static_cast<Query*>(info->ClientData));
            if (info->ResultCode != EOS_EResult::EOS_Success) {
                MEALKIT_WARN("EOS: leaderboard query failed (%s)", EOS_EResult_ToString(info->ResultCode));
                q->out->state = LeaderboardState::Failed;
                return;
            }
            EOS_Leaderboards_GetLeaderboardRecordCountOptions countOptions = {};
            countOptions.ApiVersion = EOS_LEADERBOARDS_GETLEADERBOARDRECORDCOUNT_API_LATEST;
            u32 total = EOS_Leaderboards_GetLeaderboardRecordCount(q->handle, &countOptions);
            if (total > q->count) total = q->count;
            q->out->entries.clear();
            for (u32 i = 0; i < total; ++i) {
                EOS_Leaderboards_CopyLeaderboardRecordByIndexOptions c = {};
                c.ApiVersion = EOS_LEADERBOARDS_COPYLEADERBOARDRECORDBYINDEX_API_LATEST;
                c.LeaderboardRecordIndex = i;
                EOS_Leaderboards_LeaderboardRecord* record = nullptr;
                if (EOS_Leaderboards_CopyLeaderboardRecordByIndex(q->handle, &c, &record) != EOS_EResult::EOS_Success) continue;
                LeaderboardEntry e;
                e.userId = hashUserId(record->UserId);
                if (record->UserDisplayName) e.name = record->UserDisplayName;
                e.rank = static_cast<i32>(record->Rank);
                e.score = record->Score;
                q->out->entries.push_back(e);
                EOS_Leaderboards_LeaderboardRecord_Release(record);
            }
            // The own record, if it is in the loaded part of the board
            q->out->ownRank = 0;
            q->out->ownScore = 0;
            EOS_Leaderboards_CopyLeaderboardRecordByUserIdOptions own = {};
            own.ApiVersion = EOS_LEADERBOARDS_COPYLEADERBOARDRECORDBYUSERID_API_LATEST;
            own.UserId = q->user;
            EOS_Leaderboards_LeaderboardRecord* record = nullptr;
            if (EOS_Leaderboards_CopyLeaderboardRecordByUserId(q->handle, &own, &record) == EOS_EResult::EOS_Success) {
                q->out->ownRank = static_cast<i32>(record->Rank);
                q->out->ownScore = record->Score;
                EOS_Leaderboards_LeaderboardRecord_Release(record);
            }
            q->out->state = LeaderboardState::Ready;
        });
}

} // namespace mealkit::online
