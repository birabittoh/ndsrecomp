// online_lobby.cpp -- see online_lobby.h.

#include "net/online_lobby.h"

#include "net/ice_link.h"
#include "net/lobby_json.h"
#include "net/lobby_ws.h"
#include "net/mp_beacon.h"
#include "net/netplay_chat.h"
#include "wifi_net.h"

#include "recomp_net/auth.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;
using mpnet::Json;
using mpnet::JsonOp;

constexpr auto kListInterval = std::chrono::seconds(3);
constexpr auto kPingInterval = std::chrono::seconds(10);
// The server answers every ping. Silence this long means the socket is
// dead (a network change leaves TCP sending into nothing without an
// error): reconnect instead of signalling into it.
constexpr auto kServerSilence = std::chrono::seconds(25);
constexpr auto kConnectBackoffMin = std::chrono::seconds(5);
constexpr auto kConnectBackoffMax = std::chrono::seconds(60);
// Beacons stop while the host's game is paused, not only when it stops
// hosting. With the radio still on, wait this long before closing.
constexpr auto kHostGoneWithRadioOn = std::chrono::seconds(30);
constexpr int kConnectTimeoutMs = 8000;
// The players' link does not need the lobby server once it is up. When the
// room is lost under it, the link is kept for as long as the players hear
// each other: the transport says hello every second and forgets a peer
// after 5 s of silence, so past this there is no session left to keep.
constexpr auto kLinkAlive = std::chrono::seconds(6);
// A guest that lost only its own connection asks for its seat again this
// often (the server may still hold the seat for the dead connection).
constexpr auto kRejoinInterval = std::chrono::seconds(30);

// Lobby beacons, for a game's own host list: a
// runner that is in no lobby asks each open lobby's host for its current
// beacon with the server's probe_signal (open to a client that has not
// joined) and replays it into its own radio, so the game lists the lobby
// in its own join menu. Our own probe types; recomp-net's ICE probes use
// 1-3.
constexpr int kProbeBeaconRequest = 5;
constexpr int kProbeBeaconReply = 6;
constexpr auto kBeaconAskInterval = std::chrono::seconds(4);
// A beacon not refreshed this long is dropped (host gone or not answering).
constexpr auto kBeaconStale = std::chrono::seconds(15);
// DQ9's list shows at most 8 hosts and drops extras at random.
constexpr size_t kMaxReplayedLobbies = 8;
// After the game asked to join a replayed host, keep that beacon going
// while the lobby is joined and the relay comes up.
constexpr auto kJoinBeaconHold = std::chrono::seconds(20);
constexpr size_t kMaxBeaconBytes = 1024;

// Tag mode (NdsNetplayHostInfo::tag): the game turns host and client by
// turns every few seconds, far too fast for a lobby per host window. While
// it is on, the runner sits in a shared tag room instead, which puts every
// member in range of every other for as long as they keep at it. Tag
// rooms carry their own game_version, so lists and joins of ordinary
// lobbies (older clients included) never see them.
constexpr const char* kTagVersionSuffix = "+tag";
constexpr const char* kTagRoomName = "Tag mode";
// Tag mode counts as on this long after the last tag beacon: a round is a
// host window, a client scan, then several seconds with the radio off.
constexpr auto kTagLinger = std::chrono::seconds(30);
// Between attempts to find or open a tag room.
constexpr auto kTagRetry = std::chrono::seconds(2);

std::string HexEncode(const std::vector<uint8_t>& bytes) {
    static const char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) {
        out.push_back(kDigits[b >> 4]);
        out.push_back(kDigits[b & 15]);
    }
    return out;
}

bool HexDecode(const std::string& text, std::vector<uint8_t>* out) {
    if (text.size() % 2 != 0) return false;
    const auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    out->clear();
    for (size_t i = 0; i < text.size(); i += 2) {
        const int hi = nibble(text[i]);
        const int lo = nibble(text[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out->push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return true;
}

// A host's beacon as the transport hands frames to the radio: TX header
// with a matching length, a beacon from a unicast BSSID that is also the
// sender, on a real channel, carrying a WMGameInfo.
bool ValidLobbyBeacon(const std::vector<uint8_t>& f) {
    if (f.size() < 12 + 24 + 12 || f.size() > kMaxBeaconBytes) return false;
    if (static_cast<size_t>(f[10] | (f[11] << 8)) != f.size() - 12)
        return false;
    if (f[9] < 1 || f[9] > 14) return false;
    const uint8_t* addr2 = f.data() + 12 + 10;
    const uint8_t* addr3 = f.data() + 12 + 16;
    if (std::memcmp(addr2, addr3, 6) != 0 || (addr3[0] & 1)) return false;
    mpnet::GameInfo info;
    return mpnet::ParseBeaconGameInfo(f.data(), f.size(), &info);
}

struct Member {
    int slot = -1;
    std::string player_id;
    std::string name;
};

struct Room {
    std::string lobby_id;
    std::string name;
    bool is_host = false;
    bool tag = false;  // a tag room
    int local_slot = -1;
    std::string host_player_id;
    int max_slots = 0;
    std::vector<Member> members;
    bool linked = false;   // IceLink::SetRoom done for this room
    int linked_slot = -1;  // the local seat it was done with
    int linked_hub = -1;
    // The server no longer has us in this room, but the link is still up
    // (HoldTick).
    bool detached = false;
    bool rejoin = false;  // detached guest: the lobby may still be there
};

const char* StateName(NdsOnlineState s) {
    switch (s) {
    case NdsOnlineState::Off: return "off";
    case NdsOnlineState::NeedSignIn: return "need sign-in";
    case NdsOnlineState::SigningIn: return "signing in";
    case NdsOnlineState::Connecting: return "connecting";
    case NdsOnlineState::Unreachable: return "unreachable";
    case NdsOnlineState::Idle: return "idle";
    case NdsOnlineState::Hosting: return "hosting";
    case NdsOnlineState::Joining: return "joining";
    case NdsOnlineState::Guest: return "guest";
    case NdsOnlineState::Error: return "error";
    }
    return "?";
}

std::string ErrorText(const std::string& code) {
    if (code == "full") return "that lobby is full";
    if (code == "gone") return "that lobby is gone";
    if (code == "version_mismatch" || code == "game_mismatch")
        return "that lobby runs a different build";
    if (code == "name_rejected" || code == "lobby_name_rejected")
        return "the server refused the lobby name; change it in the menu";
    if (code == "login_required") return "the server wants you signed in again";
    if (code == "already_in_lobby") return "already in a lobby";
    if (code == "lobby_limit") return "the server has no room for more lobbies";
    if (code == "login_required_chat")
        return "sign in with Discord to chat";
    if (code == "not_in_lobby") return "not in a lobby";
    return "server error: " + code;
}

class OnlineLobby {
public:
    void Start(const NdsOnlineConfig& config) {
        std::lock_guard<std::mutex> lock(mu_);
        if (thread_.joinable()) return;
        if (config.lobby_url.empty()) {
            std::fprintf(stderr, "[online] no online.lobby_url set: Netplay "
                                 "is not available\n");
            return;
        }
        config_ = config;
        enabled_ = config.enabled;
        direct_ = config.direct;
        lobby_name_ = config.lobby_name;
        sign_in_request_ = config.sign_in;
        auto_join_ = config.join;
        if (enabled_) NewLinkLocked();
        quit_ = false;
        thread_ = std::thread([this] { Run(); });
    }

    void Stop() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!thread_.joinable()) return;
            quit_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }

    void SetEnabled(bool on) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (enabled_ == on) return;
            enabled_ = on;
            if (on) NewLinkLocked();
            else DropLinkLocked();
        }
        cv_.notify_all();
    }

    bool Enabled() {
        std::lock_guard<std::mutex> lock(mu_);
        return enabled_;
    }

    void SetDirect(bool on) {
        std::lock_guard<std::mutex> lock(mu_);
        direct_ = on;
        if (link_) link_->SetDirect(on);
    }

    bool Direct() {
        std::lock_guard<std::mutex> lock(mu_);
        return direct_;
    }

    void SetLobbyName(const std::string& name) {
        std::lock_guard<std::mutex> lock(mu_);
        lobby_name_ = name;
    }

    std::string LobbyName() {
        std::lock_guard<std::mutex> lock(mu_);
        return lobby_name_;
    }

    bool Running() {
        std::lock_guard<std::mutex> lock(mu_);
        return thread_.joinable();
    }

    void SignIn() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            sign_in_request_ = true;
        }
        cv_.notify_all();
    }

    void SignOut() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            sign_out_request_ = true;
        }
        cv_.notify_all();
    }

    void SetBrowsing(bool on) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            browsing_ = on;
        }
        cv_.notify_all();
    }

    std::vector<NdsOnlineLobbyRow> Lobbies() {
        std::lock_guard<std::mutex> lock(mu_);
        return rows_;
    }

    void Join(const std::string& id) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            join_request_ = id;
        }
        cv_.notify_all();
    }

    void Leave() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            leave_request_ = true;
        }
        cv_.notify_all();
    }

    NdsOnlineStatus Status() {
        std::lock_guard<std::mutex> lock(mu_);
        return status_;
    }

    std::shared_ptr<mpnet::IceLink> Link() {
        std::lock_guard<std::mutex> lock(mu_);
        return link_;
    }

    uint32_t LinkEpoch() const { return link_epoch_.load(); }

private:
    // ---- link ownership (mu_ held) ----------------------------------------
    void NewLinkLocked() {
        link_ = std::make_shared<mpnet::IceLink>();
        link_->SetDirect(direct_);
        link_epoch_.fetch_add(1);
    }
    void DropLinkLocked() {
        link_.reset();
        link_epoch_.fetch_add(1);
    }

    // ---- the thread ---------------------------------------------------------
    void Run() {
#ifdef _WIN32
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
        if (!config_.secret_path.empty())
            rnet_account_set_secret_path(config_.secret_path.c_str());
        rnet_account_init(config_.lobby_url.c_str());
        std::fprintf(stderr, "[online] lobby server %s, game \"%s\" %s\n",
                     config_.lobby_url.c_str(), config_.game_name.c_str(),
                     config_.game_version.c_str());

        for (;;) {
            bool enabled, sign_in, sign_out, leave, browsing;
            std::string join, lobby_name;
            std::shared_ptr<mpnet::IceLink> link;
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (quit_) break;
                enabled = enabled_;
                sign_in = sign_in_request_;
                sign_out = sign_out_request_;
                leave = leave_request_;
                browsing = browsing_;
                join.swap(join_request_);
                lobby_name = lobby_name_;
                link = link_;
                sign_in_request_ = sign_out_request_ = leave_request_ = false;
            }
            link_ref_ = link;
            lobby_name_now_ = lobby_name;
            browsing_now_ = browsing || !auto_join_.empty();
            Step(enabled, sign_in, sign_out, leave, join);
            if (!ws_.IsOpen()) {
                std::unique_lock<std::mutex> lock(mu_);
                cv_.wait_for(lock, std::chrono::milliseconds(100));
            }
        }
        LeaveRoom("shutting down");
        ws_.Close();
        if (link_ref_) link_ref_->ClearRoom();
        link_ref_.reset();
#ifdef _WIN32
        WSACleanup();
#endif
    }

    void Step(bool enabled, bool sign_in, bool sign_out, bool leave,
              const std::string& join) {
        rnet_account_pump();
        const auto now = Clock::now();

        if (sign_out) {
            Disconnect("signed out");
            rnet_account_sign_out();
        }
        if (room_.detached) HoldTick(now, leave);
        if (sign_in && rnet_account_state() != RNET_ACCOUNT_SIGNED_IN &&
            rnet_account_state() != RNET_ACCOUNT_WAITING) {
            std::fprintf(stderr,
                         "[online] Discord sign-in: opening the browser\n");
            rnet_account_login_begin();
            logged_sign_in_error_.clear();
        }
        // The reason a sign-in failed is only shown while the server wants
        // one, so the log gets it whenever it changes.
        if (rnet_account_state() == RNET_ACCOUNT_FAILED) {
            const char* err = rnet_account_error();
            if (logged_sign_in_error_ != (err ? err : "")) {
                logged_sign_in_error_ = err ? err : "";
                std::fprintf(stderr, "[online] Discord sign-in failed: %s\n",
                             logged_sign_in_error_.c_str());
            }
        }

        if (!enabled) {
            if (ws_.IsOpen()) Disconnect("Netplay off");
            ForgetBeacons();
            Publish(NdsOnlineState::Off, "Off");
            return;
        }
        if (config_.game_name.empty()) {
            Publish(NdsOnlineState::Error, "this build has no game name for "
                                           "the lobby server");
            return;
        }

        // A server that wants Discord sign-in says so (login_required);
        // until then, and on servers that do not, connect as a guest.
        const char* session = rnet_account_session();
        const std::string session_now = session ? session : "";
        if (need_login_ && !session_now.empty() &&
            session_now != refused_session_) {
            need_login_ = false;
            next_connect_ = {};
        }
        if (need_login_) {
            if (rnet_account_state() == RNET_ACCOUNT_WAITING) {
                Publish(NdsOnlineState::SigningIn,
                        "Waiting for Discord sign-in in the browser");
            } else if (rnet_account_state() == RNET_ACCOUNT_FAILED) {
                const char* err = rnet_account_error();
                Publish(NdsOnlineState::NeedSignIn,
                        std::string("Sign-in failed: ") +
                            (err && err[0] ? err : "unknown error"));
            } else {
                Publish(NdsOnlineState::NeedSignIn,
                        "Sign in with Discord to play online");
            }
            return;
        }

        if (!ws_.IsOpen()) {
            if (now < next_connect_) return;
            // A stored key is being redeemed: connect with its session.
            if (rnet_account_state() == RNET_ACCOUNT_WAITING &&
                session_now.empty()) {
                Publish(NdsOnlineState::SigningIn, "Signing in");
                return;
            }
            Publish(NdsOnlineState::Connecting,
                    "Connecting to the lobby server");
            std::string error;
            if (!ws_.Connect(config_.lobby_url, kConnectTimeoutMs, &error)) {
                connect_backoff_ = std::min<Clock::duration>(
                    kConnectBackoffMax,
                    std::max<Clock::duration>(kConnectBackoffMin,
                                              connect_backoff_ * 2));
                next_connect_ = Clock::now() + connect_backoff_;
                Publish(NdsOnlineState::Unreachable,
                        "Lobby server unreachable (" + error + "), retrying");
                return;
            }
            std::fprintf(stderr, "[online] connected to the lobby server\n");
            welcomed_ = false;
            player_id_.clear();
            probes_sent_ = false;
            probe_unsupported_ = false;
            turn_ok_ = false;
            turn_error_.clear();
            last_ping_ = Clock::now();
            last_heard_ = last_ping_;
            last_list_ = {};
            rejoin_pending_ = false;
            rejoin_refused_ = false;
            rejoin_at_ = {};
        }

        std::vector<std::string> messages;
        std::string error;
        if (!ws_.Poll(20, &messages, &error)) {
            OnConnectionLost(error);
            return;
        }
        if (!messages.empty()) last_heard_ = now;
        for (const std::string& text : messages) Handle(Json::Parse(text));
        if (!ws_.IsOpen()) return;
        if (now - last_heard_ >= kServerSilence) {
            OnConnectionLost("the server went silent");
            return;
        }
        if (!welcomed_) {
            Publish(NdsOnlineState::Connecting,
                    "Connecting to the lobby server");
            return;
        }
        connect_backoff_ = {};
        // The hero's name arrives once a save is loaded, and a sign-in can
        // finish after connecting: the server takes a new hello as a
        // rename (and a session as an upgrade to the account's handle).
        if (HelloName() != hello_name_ || SessionNow() != hello_session_)
            SendHello();

        if (now - last_ping_ >= kPingInterval) {
            Send(JsonOp("ping").Text());
            last_ping_ = now;
        }
        if (leave && !room_.lobby_id.empty()) LeaveRoom("left");
        if (!join.empty()) RequestJoin(join);
        SendChat();
        if (!ws_.IsOpen()) return;
        TagTick(now);
        if ((browsing_now_ || BeaconScanActive() || tag_active_) &&
            now - last_list_ >= kListInterval) {
            // Tag rooms have a version of their own: list the whole game.
            JsonOp list("list");
            list.Str("game_name", config_.game_name);
            if (!tag_active_) list.Str("game_version", config_.game_version);
            Send(list.Text());
            last_list_ = now;
        }
        HostLogic(now);
        TagLogic(now);
        BeaconLogic(now);
        RejoinLogic(now);
        LinkLogic(now);
        PublishRoom();
    }

    // ---- connection -----------------------------------------------------

    bool Send(const std::string& text) {
        if (!ws_.IsOpen()) return false;
        if (!ws_.SendText(text)) {
            OnConnectionLost("send failed");
            return false;
        }
        return true;
    }

    void Disconnect(const char* why) {
        if (!ws_.IsOpen()) return;
        LeaveRoom(why);
        ws_.Close();
        welcomed_ = false;
        ForgetBeacons();
        std::fprintf(stderr, "[online] disconnected from the lobby server (%s)\n",
                     why);
    }

    void OnConnectionLost(const std::string& why) {
        std::fprintf(stderr, "[online] lobby connection lost: %s\n",
                     why.c_str());
        ws_.Close();
        welcomed_ = false;
        ForgetBeacons();
        if (!DetachRoom(true)) ClearRoom();
        connect_backoff_ =
            std::max<Clock::duration>(kConnectBackoffMin, connect_backoff_);
        next_connect_ = Clock::now() + connect_backoff_;
        Publish(NdsOnlineState::Unreachable,
                "Lobby connection lost (" + why + "), retrying");
    }

    // ---- identity -----------------------------------------------------------

    static std::string SessionNow() {
        const char* session = rnet_account_session();
        return session ? session : "";
    }

    // The name this runner asks for: the chat's (the title's player, else
    // the signed-in handle). A server that knows the account names the seat
    // after its handle whatever is sent. Empty leaves the server's own.
    static std::string HelloName() { return nds_netplay_chat_known_name(); }

    void SendHello() {
        hello_name_ = HelloName();
        hello_session_ = SessionNow();
        JsonOp hello("hello");
        if (!hello_name_.empty()) hello.Str("display_name", hello_name_);
        hello.Str("game_name", config_.game_name);
        if (!hello_session_.empty()) hello.Str("session", hello_session_);
        Send(hello.Text());
    }

    // ---- server messages --------------------------------------------------

    void Handle(const Json& msg) {
        if (!msg.IsObject()) return;
        const std::string op = msg.Str("op", "");
        if (op == "welcome") {
            player_id_ = msg.Str("player_id", "");
            welcomed_ = !player_id_.empty();
            SendHello();
            if (!TurnOverride()) Send(JsonOp("get_turn_credentials").Text());
        } else if (op == "turn_credentials") {
            OnTurn(msg);
        } else if (op == "lobby_list") {
            OnList(msg);
        } else if (op == "created") {
            OnCreated(msg);
        } else if (op == "joined") {
            OnJoined(msg);
        } else if (op == "lobby_update") {
            OnUpdate(msg);
        } else if (op == "lobby_closed" || op == "kicked") {
            if (msg.Str("lobby_id", "") == room_.lobby_id ||
                msg.Str("lobby_id", "").empty()) {
                std::fprintf(stderr, "[online] lobby closed\n");
                // The server closes a lobby when the host's connection to it
                // drops, which says nothing about the link to the host.
                if (op == "kicked" || !DetachRoom(false)) ClearRoom();
            }
        } else if (op == "signal") {
            OnSignal(msg);
        } else if (op == "probe_signal") {
            OnProbeSignal(msg);
        } else if (op == "chat") {
            OnChat(msg);
        } else if (op == "error") {
            OnError(msg.Str("code", ""));
        }
        // hello_ok, pong, left, server_chat: nothing.
    }

    // A line of this room's chat (net/netplay_chat.h), ours included.
    void OnChat(const Json& msg) {
        const std::string lobby = msg.Str("lobby_id", "");
        if (room_.lobby_id.empty() ||
            (!lobby.empty() && lobby != room_.lobby_id))
            return;
        NdsChatLine line;
        line.source = msg.Bool("system", false) ? NdsChatSource::System
                                                : NdsChatSource::Online;
        line.self = !player_id_.empty() &&
                    msg.Str("from_player_id", "") == player_id_;
        line.from = msg.Str("from", "");
        line.text = msg.Str("text", "");
        line.mid = msg.Str("mid", "");
        nds_netplay_chat_push(std::move(line));
    }

    // Lines queued by nds_netplay_chat_send, while in a room.
    void SendChat() {
        std::string text;
        while (nds_netplay_chat_take_online(&text)) {
            if (room_.lobby_id.empty() || room_.detached) continue;
            if (!Send(JsonOp("chat").Str("text", text).Text())) return;
            last_chat_sent_ = Clock::now();
        }
    }

    // Test aid: NDS_ONLINE_TURN=host:port:user:pass replaces the server's
    // TURN credentials (a local server has no coturn; online_lobby_test
    // runs libjuice's TURN server instead).
    bool TurnOverride() {
        const char* env = std::getenv("NDS_ONLINE_TURN");
        if (!env || !env[0]) return false;
        const std::string text = env;
        const size_t a = text.find(':');
        const size_t b = a == std::string::npos ? a : text.find(':', a + 1);
        const size_t c = b == std::string::npos ? b : text.find(':', b + 1);
        if (c == std::string::npos) {
            std::fprintf(stderr, "[online] NDS_ONLINE_TURN must be "
                                 "host:port:user:pass, ignored\n");
            return false;
        }
        turn_.host = text.substr(0, a);
        turn_.port = static_cast<uint16_t>(
            std::atoi(text.substr(a + 1, b - a - 1).c_str()));
        turn_.user = text.substr(b + 1, c - b - 1);
        turn_.pass = text.substr(c + 1);
        turn_ok_ = true;
        std::fprintf(stderr, "[online] relay %s:%u (NDS_ONLINE_TURN)\n",
                     turn_.host.c_str(), static_cast<unsigned>(turn_.port));
        return true;
    }

    void OnTurn(const Json& msg) {
        if (!msg.Bool("ok", false)) {
            turn_error_ = "The lobby server has no relay (" +
                          msg.Str("error", "no TURN credentials") + ")";
            turn_ok_ = false;
            return;
        }
        turn_error_.clear();
        turn_.host = msg.Str("turn_host", "");
        turn_.port = static_cast<uint16_t>(msg.Int("turn_port", 3478));
        turn_.user = msg.Str("username", "");
        turn_.pass = msg.Str("password", "");
        turn_ok_ = !turn_.host.empty() && !turn_.user.empty();
        if (turn_ok_)
            std::fprintf(stderr, "[online] relay %s:%u\n", turn_.host.c_str(),
                         static_cast<unsigned>(turn_.port));
    }

    void OnList(const Json& msg) {
        std::vector<NdsOnlineLobbyRow> rows;
        std::vector<NdsOnlineLobbyRow> tag_rows;
        const std::string tag_version = TagVersion();
        const Json& lobbies = msg["lobbies"];
        for (size_t i = 0; i < lobbies.size(); ++i) {
            const Json& l = lobbies[i];
            const std::string version = l.Str("game_version", "");
            if (l.Str("game_name", "") != config_.game_name ||
                (version != config_.game_version && version != tag_version) ||
                l.Bool("has_password", false))
                continue;
            NdsOnlineLobbyRow row;
            row.lobby_id = l.Str("lobby_id", "");
            row.name = l.Str("name", "");
            row.country = l.Str("host_country", "");
            row.players = l.Int("player_count", 0);
            row.max_slots = l.Int("max_slots", 0);
            if (row.lobby_id.empty()) continue;
            (version == tag_version ? tag_rows : rows).push_back(std::move(row));
        }
        // A list filtered by version (sent while not in tag mode) says
        // nothing about tag rooms.
        if (!tag_rows.empty() || tag_active_) {
            tag_rows_ = std::move(tag_rows);
            tag_list_at_ = Clock::now();
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            rows_ = rows;
        }
        if (!auto_join_.empty() && room_.lobby_id.empty() && !join_pending_) {
            for (const auto& row : rows) {
                if (auto_join_ == "first" ? row.players < row.max_slots
                                          : row.lobby_id == auto_join_) {
                    std::fprintf(stderr,
                                 "[online] --netplay-join: joining \"%s\"\n",
                                 row.name.c_str());
                    auto_join_.clear();
                    RequestJoin(row.lobby_id);
                    break;
                }
            }
        }
    }

    static std::vector<Member> ParseSlots(const Json& slots) {
        std::vector<Member> out;
        for (size_t i = 0; i < slots.size(); ++i) {
            Member m;
            m.slot = slots[i].Int("slot", -1);
            m.player_id = slots[i].Str("player_id", "");
            m.name = slots[i].Str("display_name", "");
            if (m.slot >= 0 && m.slot < mpnet::kMaxSeats &&
                !m.player_id.empty())
                out.push_back(std::move(m));
        }
        return out;
    }

    void OnCreated(const Json& msg) {
        create_pending_ = false;
        room_ = Room{};
        room_.lobby_id = msg.Str("lobby_id", "");
        room_.name = pending_name_;
        room_.is_host = true;
        room_.tag = pending_tag_;
        room_.local_slot = msg.Int("local_slot", 0);
        room_.host_player_id = player_id_;
        room_.max_slots = msg.Int("max_slots", 0);
        room_.members = ParseSlots(msg["slots"]);
        std::fprintf(stderr, "[online] lobby \"%s\" open, %d seats\n",
                     room_.name.c_str(), room_.max_slots);
    }

    void OnJoined(const Json& msg) {
        if (rejoin_pending_) {
            OnRejoined(msg);
            return;
        }
        join_pending_ = false;
        const std::string id = msg.Str("lobby_id", "");
        if (msg.Bool("spectator", false)) {
            // A gallery seat is no radio; never sit in one.
            Send(JsonOp("leave").Text());
            Publish(NdsOnlineState::Error, "that lobby is full");
            return;
        }
        room_ = Room{};
        room_.lobby_id = id;
        room_.name = pending_name_;
        room_.is_host = false;
        room_.tag = pending_tag_;
        room_.local_slot = msg.Int("local_slot", -1);
        std::fprintf(stderr, "[online] joined \"%s\", seat %d\n",
                     room_.name.c_str(), room_.local_slot);
    }

    void OnUpdate(const Json& msg) {
        if (room_.lobby_id.empty() || room_.detached ||
            msg.Str("lobby_id", "") != room_.lobby_id)
            return;
        const auto before = room_.members.size();
        room_.members = ParseSlots(msg["slots"]);
        room_.host_player_id = msg.Str("host_player_id", room_.host_player_id);
        room_.max_slots = msg.Int("max_slots", room_.max_slots);
        for (const auto& m : room_.members)
            if (m.player_id == player_id_) room_.local_slot = m.slot;
        if (room_.members.size() != before)
            std::fprintf(stderr, "[online] lobby \"%s\": %zu of %d seats taken\n",
                         room_.name.c_str(), room_.members.size(),
                         room_.max_slots);
    }

    void OnSignal(const Json& msg) {
        if (room_.lobby_id.empty() || room_.detached || !link_ref_) return;
        const int type = msg.Int("type", 0);
        if (type != mpnet::kIceSignalSdp && type != mpnet::kIceSignalCandidate &&
            type != mpnet::kIceSignalDone)
            return;
        const std::string from = msg.Str("from_player_id", "");
        const Member* m = MemberById(from);
        if (!m) return;
        // A guest offers as soon as it is seated, and its offer can come
        // in the same poll as the lobby_update that seats it: give the
        // link the new seat first, or the hub drops the offer.
        if (!SyncLink()) return;
        // The seat's link still carries the player who had it before.
        if (room_.is_host) {
            const auto owner = seat_owner_.find(m->slot);
            if (owner != seat_owner_.end() && owner->second != from) return;
        }
        mpnet::IceSignal s;
        s.seat = m->slot;
        s.type = type;
        s.gen = msg.Int("flag", 0);
        s.text = msg.Str("text", "");
        link_ref_->PushSignal(s);
    }

    void OnError(const std::string& code) {
        // A server older than probe_signal (recomp-net-server a39d1d4):
        // no lobby beacons on this connection, nothing else is wrong.
        if (code == "unknown_op" && probes_sent_) {
            if (!probe_unsupported_)
                std::fprintf(stderr, "[online] the lobby server has no "
                             "probe_signal: lobbies will not show in the "
                             "game's join menu\n");
            probe_unsupported_ = true;
            return;
        }
        std::fprintf(stderr, "[online] server error: %s\n", code.c_str());
        if (rejoin_pending_ && code != "login_required") {
            // Asked again after kRejoinInterval, unless the lobby is gone.
            rejoin_pending_ = false;
            if (code == "gone") room_.rejoin = false;
            return;
        }
        // A refused chat line: said where the line would have shown.
        // not_in_lobby answers other ops too, so only just after a line.
        const bool chat_refused =
            code == "login_required_chat" ||
            (code == "not_in_lobby" &&
             Clock::now() - last_chat_sent_ < std::chrono::seconds(5));
        if (chat_refused) {
            NdsChatLine line;
            line.text = ErrorText(code);
            nds_netplay_chat_push(std::move(line));
            if (code == "login_required_chat") return;
        }
        if (code == "login_required") {
            // Wait for a session this server has not refused yet.
            const char* session = rnet_account_session();
            refused_session_ = session ? session : "";
            need_login_ = true;
            Disconnect("sign-in required");
            return;
        }
        if (create_pending_) {
            create_pending_ = false;
            // Do not reopen until the name or the hosting state changes.
            create_refused_name_ = pending_name_;
        }
        if (join_pending_) join_pending_ = false;
        last_error_ = ErrorText(code);
        last_error_at_ = Clock::now();
    }

    // ---- hosting ------------------------------------------------------------

    std::string LobbyName(const NdsNetplayHostInfo& info) const {
        if (!lobby_name_now_.empty()) return lobby_name_now_;
        if (info.host_name[0]) return std::string(info.host_name) + "'s lobby";
        return "Lobby";
    }

    void HostLogic(Clock::time_point now) {
        // Tag mode has its own rooms (TagLogic).
        if (tag_active_ || room_.tag) return;
        NdsNetplayHostInfo info;
        const bool hosting = nds_netplay_host_info(&info);
        if (hosting) host_seen_ = now;

        if (room_.is_host && !room_.lobby_id.empty()) {
            // Closed in the game: the radio went off, or beacons have been
            // gone too long for a pause.
            const bool radio = nds_wifi_local_mp_radio_on();
            if (!hosting && (!radio || now - host_seen_ > kHostGoneWithRadioOn))
                LeaveRoom("hosting ended in the game");
            return;
        }
        if (!hosting) {
            create_refused_name_.clear();
            return;
        }
        if (!room_.lobby_id.empty() || join_pending_) {
            if (!host_while_guest_logged_) {
                std::fprintf(stderr,
                             "[online] hosting in the game while in another "
                             "lobby: no lobby opened\n");
                host_while_guest_logged_ = true;
            }
            return;
        }
        host_while_guest_logged_ = false;
        if (create_pending_ || !turn_ok_ || !info.accepting ||
            info.free_slots <= 0)
            return;
        const std::string name = LobbyName(info);
        if (name == create_refused_name_) return;
        pending_name_ = name;
        pending_tag_ = false;
        create_pending_ = true;
        const int max_slots = std::min(1 + info.free_slots, mpnet::kMaxSeats);
        std::fprintf(stderr, "[online] opening lobby \"%s\" (%d seats)\n",
                     name.c_str(), max_slots);
        Send(JsonOp("create")
                 .Str("name", name)
                 .Str("game_name", config_.game_name)
                 .Str("game_version", config_.game_version)
                 .Int("max_slots", max_slots)
                 .Text());
    }

    void RequestJoin(const std::string& id) {
        NdsNetplayHostInfo info;
        if (nds_netplay_host_info(&info) || room_.is_host) {
            last_error_ = "close your own multiplayer session first";
            last_error_at_ = Clock::now();
            return;
        }
        if (!room_.lobby_id.empty()) {
            if (room_.lobby_id == id && !room_.detached) return;
            LeaveRoom("joining another lobby");
        }
        pending_name_ = id;
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (const auto& row : rows_)
                if (row.lobby_id == id) pending_name_ = row.name;
        }
        pending_tag_ = false;
        join_pending_ = true;
        std::fprintf(stderr, "[online] joining \"%s\"\n", pending_name_.c_str());
        Send(JsonOp("join")
                 .Str("lobby_id", id)
                 .Str("game_name", config_.game_name)
                 .Str("game_version", config_.game_version)
                 .Text());
    }

    // Tells the server (host: close, guest: leave) and forgets the room.
    void LeaveRoom(const char* why) {
        if (room_.lobby_id.empty()) return;
        std::fprintf(stderr, "[online] leaving \"%s\" (%s)\n",
                     room_.name.c_str(), why);
        if (ws_.IsOpen() && !room_.detached)
            ws_.SendText(JsonOp(room_.is_host ? "close" : "leave").Text());
        ClearRoom();
    }

    void ClearRoom() {
        nds_netplay_chat_set_online_room(false);
        room_ = Room{};
        create_pending_ = false;
        join_pending_ = false;
        seat_owner_.clear();
        if (link_ref_) link_ref_->ClearRoom();
    }

    // ---- a room lost under a live link ----------------------------------------

    bool LinkAlive() const {
        if (!link_ref_) return false;
        for (const auto& p : link_ref_->Status())
            if (link_ref_->HeardFrom(p.seat, kLinkAlive)) return true;
        return false;
    }

    // The server dropped this room. Keeps the link and returns true when
    // the players on it still hear each other. Tag rooms are never kept:
    // the runner just looks for another.
    bool DetachRoom(bool may_rejoin) {
        if (room_.lobby_id.empty() || room_.tag || !LinkAlive()) return false;
        create_pending_ = false;
        join_pending_ = false;
        rejoin_pending_ = false;
        nds_netplay_chat_set_online_room(false);
        if (!room_.detached) {
            std::fprintf(stderr, "[online] out of \"%s\", still linked to its "
                                 "players: link kept\n",
                         room_.name.c_str());
            room_.detached = true;
            room_.rejoin = may_rejoin && !room_.is_host;
            radio_seen_ = Clock::now();
        }
        return true;
    }

    // Runs with or without the lobby server, until the session on the kept
    // link is over. A host opens a new lobby only then (HostLogic): a new
    // lobby's seats would clash with those of the players still linked.
    void HoldTick(Clock::time_point now, bool leave) {
        const char* over = nullptr;
        if (nds_wifi_local_mp_radio_on()) radio_seen_ = now;
        if (leave) over = "left";
        else if (!link_ref_ || !link_ref_->InRoom()) over = "Netplay off";
        else if (!LinkAlive()) over = "its players went silent";
        else if (!room_.is_host && now - radio_seen_ > kHostGoneWithRadioOn)
            over = "the game's radio is off";
        if (over) {
            LeaveRoom(over);
            return;
        }
        link_ref_->TakeSignals();  // nobody to carry them
        HostLogic(now);
    }

    // A detached guest whose lobby is still there takes its seat again, so
    // that the lobby's count and chat include it. The link is left alone.
    void RejoinLogic(Clock::time_point now) {
        if (!room_.detached || !room_.rejoin || !turn_ok_ || rejoin_pending_ ||
            rejoin_refused_ || now < rejoin_at_)
            return;
        rejoin_at_ = now + kRejoinInterval;
        rejoin_pending_ = true;
        Send(JsonOp("join")
                 .Str("lobby_id", room_.lobby_id)
                 .Str("game_name", config_.game_name)
                 .Str("game_version", config_.game_version)
                 .Text());
    }

    void OnRejoined(const Json& msg) {
        rejoin_pending_ = false;
        // The link is tied to the old seat, so any other is no use; and the
        // session may have ended while the server answered.
        if (!room_.detached || msg.Bool("spectator", false) ||
            msg.Str("lobby_id", "") != room_.lobby_id ||
            msg.Int("local_slot", -1) != room_.local_slot) {
            rejoin_refused_ = true;
            Send(JsonOp("leave").Text());
            return;
        }
        room_.detached = false;
        room_.rejoin = false;
        std::fprintf(stderr, "[online] back in \"%s\", seat %d\n",
                     room_.name.c_str(), room_.local_slot);
    }

    // ---- tag mode -------------------------------------------------------------

    std::string TagVersion() const {
        return config_.game_version + kTagVersionSuffix;
    }

    // Whether the game is in tag mode, from its host beacons.
    void TagTick(Clock::time_point now) {
        NdsNetplayHostInfo info;
        if (nds_netplay_host_info(&info) && info.tag) {
            if (!tag_active_) {
                std::fprintf(stderr, "[online] tag mode: looking for a tag "
                             "room\n");
                tag_since_ = now;
                tag_next_try_ = {};
            }
            tag_active_ = true;
            tag_seen_ = now;
        } else if (tag_active_ && now - tag_seen_ > kTagLinger) {
            std::fprintf(stderr, "[online] tag mode ended\n");
            tag_active_ = false;
        }
    }

    // In tag mode: sit in the fullest tag room with a free seat, or open
    // one when there is none. Out of it: leave.
    void TagLogic(Clock::time_point now) {
        if (!tag_active_) {
            if (room_.tag) LeaveRoom("tag mode ended");
            return;
        }
        // The game left whatever it was doing in an ordinary lobby.
        if (!room_.lobby_id.empty() && !room_.tag) {
            LeaveRoom("tag mode");
            return;
        }
        if (create_pending_ || join_pending_ || !turn_ok_ ||
            now < tag_next_try_)
            return;
        // Wait for a list that knows about tag rooms.
        if (tag_list_at_ < tag_since_) return;
        std::optional<NdsOnlineLobbyRow> best;
        for (const auto& r : tag_rows_) {
            if (r.lobby_id == room_.lobby_id || r.players >= r.max_slots)
                continue;
            if (!best || r.players > best->players ||
                (r.players == best->players && r.lobby_id < best->lobby_id))
                best = r;
        }
        if (!room_.lobby_id.empty()) {
            // Runners that found no room at the same time open one each:
            // a host still alone moves to a fuller room, or between two
            // lone hosts the one with the greater lobby id moves.
            if (!room_.is_host || room_.members.size() > 1 || !best ||
                (best->players <= 1 && best->lobby_id > room_.lobby_id))
                return;
            LeaveRoom("moving to a fuller tag room");
        }
        tag_next_try_ = now + kTagRetry;
        pending_tag_ = true;
        if (best) {
            pending_name_ = best->name;
            join_pending_ = true;
            std::fprintf(stderr, "[online] joining tag room %s (%d/%d)\n",
                         best->lobby_id.c_str(), best->players,
                         best->max_slots);
            Send(JsonOp("join")
                     .Str("lobby_id", best->lobby_id)
                     .Str("game_name", config_.game_name)
                     .Str("game_version", TagVersion())
                     .Text());
        } else {
            pending_name_ = kTagRoomName;
            create_pending_ = true;
            std::fprintf(stderr, "[online] opening a tag room\n");
            Send(JsonOp("create")
                     .Str("name", kTagRoomName)
                     .Str("game_name", config_.game_name)
                     .Str("game_version", TagVersion())
                     .Int("max_slots", mpnet::kMaxSeats)
                     .Text());
        }
    }

    // ---- lobby beacons -----------------------------------------------------

    // In no lobby, not hosting, the radio on: the game may be looking for
    // hosts, so the open lobbies are put in range as beacons.
    bool BeaconScanActive() const {
        return welcomed_ && turn_ok_ && room_.lobby_id.empty() &&
               !join_pending_ && !create_pending_ && !tag_active_ &&
               nds_wifi_local_mp_radio_on() && !nds_netplay_host_info(nullptr);
    }

    void OnProbeSignal(const Json& msg) {
        const int type = msg.Int("type", 0);
        const std::string lobby = msg.Str("lobby_id", "");
        const std::string from = msg.Str("from_player_id", "");
        if (type == kProbeBeaconRequest) {
            // Only the server's probe grant lets this reach a guest.
            if (!room_.is_host || lobby.empty() || lobby != room_.lobby_id ||
                from.empty())
                return;
            std::vector<uint8_t> beacon;
            if (!nds_wifi_local_mp_own_beacon(&beacon)) return;
            Send(JsonOp("probe_signal")
                     .Str("lobby_id", lobby)
                     .Str("to_player_id", from)
                     .Int("type", kProbeBeaconReply)
                     .Str("text", HexEncode(beacon))
                     .Text());
        } else if (type == kProbeBeaconReply) {
            // The server sends a host's probe reply only to a client it
            // granted a probe of that lobby: this is that lobby's host.
            const auto it = beacons_.find(lobby);
            if (it == beacons_.end()) return;
            std::vector<uint8_t> frame;
            if (!HexDecode(msg.Str("text", ""), &frame) ||
                !ValidLobbyBeacon(frame))
                return;
            if (it->second.frame.empty())
                std::fprintf(stderr, "[online] beacon of lobby %s: host "
                             "%02x:%02x:%02x:%02x:%02x:%02x channel %u\n",
                             lobby.c_str(), frame[12 + 16], frame[12 + 17],
                             frame[12 + 18], frame[12 + 19], frame[12 + 20],
                             frame[12 + 21], static_cast<unsigned>(frame[9]));
            it->second.frame = std::move(frame);
            it->second.got = Clock::now();
        }
    }

    std::string LobbyByBssid(const uint8_t bssid[6]) const {
        for (const auto& [id, b] : beacons_)
            if (!b.frame.empty() &&
                std::memcmp(b.frame.data() + 12 + 16, bssid, 6) == 0)
                return id;
        return {};
    }

    void BeaconLogic(Clock::time_point now) {
        uint8_t bssid[6];
        if (nds_wifi_local_mp_take_join_request(bssid)) {
            const std::string id = LobbyByBssid(bssid);
            if (!id.empty() && room_.lobby_id.empty() && !join_pending_) {
                std::fprintf(stderr, "[online] the game is joining lobby %s\n",
                             id.c_str());
                beacon_join_id_ = id;
                beacon_join_at_ = now;
                RequestJoin(id);
            }
        }
        if (!beacon_join_id_.empty() && now - beacon_join_at_ > kJoinBeaconHold)
            beacon_join_id_.clear();

        std::vector<std::vector<uint8_t>> frames;
        if (BeaconScanActive()) {
            std::vector<NdsOnlineLobbyRow> rows;
            {
                std::lock_guard<std::mutex> lock(mu_);
                rows = rows_;
            }
            rows.erase(std::remove_if(rows.begin(), rows.end(),
                                      [](const NdsOnlineLobbyRow& r) {
                                          return r.players >= r.max_slots;
                                      }),
                       rows.end());
            std::stable_sort(rows.begin(), rows.end(),
                             [](const NdsOnlineLobbyRow& a,
                                const NdsOnlineLobbyRow& b) {
                                 return a.max_slots - a.players >
                                        b.max_slots - b.players;
                             });
            if (rows.size() > kMaxReplayedLobbies)
                rows.resize(kMaxReplayedLobbies);
            for (auto it = beacons_.begin(); it != beacons_.end();) {
                const bool listed = std::any_of(
                    rows.begin(), rows.end(),
                    [&](const NdsOnlineLobbyRow& r) {
                        return r.lobby_id == it->first;
                    });
                if (listed || it->first == beacon_join_id_) ++it;
                else it = beacons_.erase(it);
            }
            for (const auto& row : rows) {
                LobbyBeacon& b = beacons_[row.lobby_id];
                if (!probe_unsupported_ &&
                    (b.asked == Clock::time_point{} ||
                     now - b.asked >= kBeaconAskInterval)) {
                    b.asked = now;
                    probes_sent_ = true;
                    Send(JsonOp("probe_signal")
                             .Str("lobby_id", row.lobby_id)
                             .Int("type", kProbeBeaconRequest)
                             .Str("text", "")
                             .Text());
                }
                if (!b.frame.empty() && now - b.got < kBeaconStale)
                    frames.push_back(b.frame);
            }
        } else if (!beacon_join_id_.empty()) {
            const auto it = beacons_.find(beacon_join_id_);
            if (it != beacons_.end() && !it->second.frame.empty())
                frames.push_back(it->second.frame);
        }
        PublishReplay(std::move(frames));
    }

    void PublishReplay(std::vector<std::vector<uint8_t>> frames) {
        if (frames == replayed_) return;
        replayed_ = frames;
        nds_wifi_local_mp_set_replay_beacons(std::move(frames));
    }

    void ForgetBeacons() {
        beacons_.clear();
        beacon_join_id_.clear();
        PublishReplay({});
    }

    // ---- the link -----------------------------------------------------------

    const Member* MemberById(const std::string& id) const {
        for (const auto& m : room_.members)
            if (m.player_id == id) return &m;
        return nullptr;
    }

    const Member* MemberBySlot(int slot) const {
        for (const auto& m : room_.members)
            if (m.slot == slot) return &m;
        return nullptr;
    }

    // Brings the link's room and peer seats in line with room_. False
    // while there is no room to link yet.
    bool SyncLink() {
        if (!link_ref_ || room_.detached) return false;
        if (room_.lobby_id.empty() || !turn_ok_) {
            if (link_ref_->InRoom()) link_ref_->ClearRoom();
            return false;
        }
        const Member* hub = MemberById(room_.host_player_id);
        if (!hub || room_.local_slot < 0) return false;
        if (!link_ref_->InRoom() || room_.linked_slot != room_.local_slot ||
            room_.linked_hub != hub->slot) {
            link_ref_->SetRoom(room_.local_slot, hub->slot, turn_);
            room_.linked = true;
            room_.linked_slot = room_.local_slot;
            room_.linked_hub = hub->slot;
        }
        std::vector<int> seats;
        if (room_.is_host) {
            // A guest that is out of the lobby but still heard keeps its
            // link, and its seat's: whoever sits there next has to wait.
            for (auto it = seat_owner_.begin(); it != seat_owner_.end();) {
                const Member* m = MemberBySlot(it->first);
                if (m && m->player_id == it->second) {
                    ++it;
                } else if (link_ref_->HeardFrom(it->first, kLinkAlive)) {
                    if (!m) seats.push_back(it->first);
                    ++it;
                } else {
                    it = seat_owner_.erase(it);
                }
            }
            for (const auto& m : room_.members) {
                if (m.slot == room_.local_slot) continue;
                seats.push_back(m.slot);
                seat_owner_.emplace(m.slot, m.player_id);
            }
        } else {
            seats.push_back(hub->slot);
        }
        std::sort(seats.begin(), seats.end());
        if (seats != linked_seats_ || !peers_set_) {
            link_ref_->SetPeers(seats);
            linked_seats_ = seats;
            peers_set_ = true;
        }
        return true;
    }

    void LinkLogic(Clock::time_point now) {
        if (!SyncLink()) return;
        link_ref_->Poll(now);
        for (const mpnet::IceSignal& s : link_ref_->TakeSignals()) {
            const Member* to = MemberBySlot(s.seat);
            if (!to) continue;
            Send(JsonOp("signal")
                     .Str("lobby_id", room_.lobby_id)
                     .Str("to_player_id", to->player_id)
                     .Int("type", s.type)
                     .Int("flag", s.gen)
                     .Str("text", s.text)
                     .Text());
        }
    }

    // ---- status ---------------------------------------------------------------

    void PublishRoom() {
        nds_netplay_chat_set_online_room(welcomed_ && ws_.IsOpen() &&
                                         !room_.detached &&
                                         !room_.lobby_id.empty());
        int linked = 0;
        if (link_ref_)
            for (const auto& p : link_ref_->Status())
                if (p.relay) ++linked;
        if (room_.lobby_id.empty()) {
            linked_seats_.clear();
            peers_set_ = false;
            if (join_pending_) {
                Publish(NdsOnlineState::Joining,
                        "Joining \"" + pending_name_ + "\"");
            } else if (create_pending_) {
                Publish(NdsOnlineState::Hosting,
                        "Opening lobby \"" + pending_name_ + "\"");
            } else if (tag_active_ && turn_ok_) {
                Publish(NdsOnlineState::Idle,
                        "Online: tag mode, looking for players");
            } else if (!turn_ok_) {
                if (turn_error_.empty())
                    Publish(NdsOnlineState::Connecting, "Waiting for the relay");
                else
                    Publish(NdsOnlineState::Error, turn_error_);
            } else if (!last_error_.empty() &&
                       Clock::now() - last_error_at_ < std::chrono::seconds(10)) {
                Publish(NdsOnlineState::Idle, "Online: " + last_error_);
            } else {
                Publish(NdsOnlineState::Idle,
                        "Online: open lobbies show in the game's join menu");
            }
            return;
        }
        const int players = static_cast<int>(room_.members.size());
        if (room_.detached) {
            Publish(room_.is_host ? NdsOnlineState::Hosting
                                  : NdsOnlineState::Guest,
                    "Out of \"" + room_.name +
                        "\", still linked to its players",
                    players, linked);
            return;
        }
        char count[32];
        std::snprintf(count, sizeof(count), " (%d/%d)", players,
                      room_.max_slots);
        if (room_.tag) {
            char text[96];
            std::snprintf(text, sizeof(text),
                          "Online: tag mode, %d other player%s in range",
                          players - 1, players == 2 ? "" : "s");
            Publish(room_.is_host ? NdsOnlineState::Hosting
                                  : NdsOnlineState::Guest,
                    text, players, linked);
        } else if (room_.is_host) {
            Publish(NdsOnlineState::Hosting,
                    "Hosting \"" + room_.name + "\"" + count, players,
                    linked);
        } else if (linked == 0) {
            Publish(NdsOnlineState::Guest,
                    "In \"" + room_.name + "\"" + count +
                        ": connecting to the host",
                    players, linked);
        } else {
            Publish(NdsOnlineState::Guest,
                    "In \"" + room_.name + "\"" + count +
                        ": join the host from the game's multiplayer menu",
                    players, linked);
        }
    }

    void Publish(NdsOnlineState state, const std::string& text, int players = 0,
                 int linked = 0) {
        NdsOnlineStatus s;
        s.state = state;
        s.text = text;
        const char* handle = rnet_account_handle();
        if (rnet_account_state() == RNET_ACCOUNT_SIGNED_IN && handle)
            s.account = handle;
        s.lobby_id = room_.lobby_id;
        s.lobby_name = room_.name;
        s.players = players;
        s.max_slots = room_.max_slots;
        s.linked = linked;
        bool changed;
        {
            std::lock_guard<std::mutex> lock(mu_);
            changed = status_.state != s.state || status_.text != s.text ||
                      status_.linked != s.linked;
            status_ = s;
        }
        if (changed)
            std::fprintf(stderr, "[online] status: %s: %s\n", StateName(state),
                         text.c_str());
    }

    // ---- members ------------------------------------------------------------

    std::mutex mu_;
    std::condition_variable cv_;
    std::thread thread_;
    bool quit_ = false;
    NdsOnlineConfig config_;
    // Requests, under mu_.
    bool enabled_ = false;
    bool direct_ = false;
    bool sign_in_request_ = false;
    std::string logged_sign_in_error_;  // the last failure written to the log
    bool sign_out_request_ = false;
    bool leave_request_ = false;
    bool browsing_ = false;
    std::string join_request_;
    std::string lobby_name_;
    // Published, under mu_.
    NdsOnlineStatus status_;
    std::vector<NdsOnlineLobbyRow> rows_;
    std::shared_ptr<mpnet::IceLink> link_;
    std::atomic<uint32_t> link_epoch_{0};

    // The thread's own.
    std::shared_ptr<mpnet::IceLink> link_ref_;
    std::string lobby_name_now_;
    bool browsing_now_ = false;
    Clock::time_point last_chat_sent_{};
    std::string auto_join_;
    mpnet::WsClient ws_;
    bool welcomed_ = false;
    bool need_login_ = false;
    std::string refused_session_;
    std::string player_id_;
    // What the last hello carried.
    std::string hello_name_;
    std::string hello_session_;
    mpnet::TurnConfig turn_;
    bool turn_ok_ = false;
    std::string turn_error_;
    Clock::time_point next_connect_{};
    Clock::duration connect_backoff_{};
    Clock::time_point last_ping_{};
    Clock::time_point last_heard_{};
    Clock::time_point last_list_{};
    Clock::time_point host_seen_{};
    Room room_;
    bool create_pending_ = false;
    bool join_pending_ = false;
    std::string pending_name_;
    bool pending_tag_ = false;  // the pending create / join is a tag room
    std::string create_refused_name_;
    // Tag mode: whether the game is in it, and the tag rooms listed.
    bool tag_active_ = false;
    Clock::time_point tag_seen_{};   // the last tag beacon
    Clock::time_point tag_since_{};  // tag mode turned on
    Clock::time_point tag_next_try_{};
    std::vector<NdsOnlineLobbyRow> tag_rows_;
    Clock::time_point tag_list_at_{};
    bool host_while_guest_logged_ = false;
    std::vector<int> linked_seats_;
    // Hub: the player each seat's link belongs to.
    std::map<int, std::string> seat_owner_;
    // Detached rooms.
    Clock::time_point radio_seen_{};
    bool rejoin_pending_ = false;
    bool rejoin_refused_ = false;  // this connection: seated elsewhere
    Clock::time_point rejoin_at_{};
    bool peers_set_ = false;
    std::string last_error_;
    Clock::time_point last_error_at_{};
    // Lobby beacons, by lobby id: the host's last answer and when we asked.
    struct LobbyBeacon {
        std::vector<uint8_t> frame;
        Clock::time_point got{};
        Clock::time_point asked{};
    };
    std::map<std::string, LobbyBeacon> beacons_;
    std::vector<std::vector<uint8_t>> replayed_;  // as last handed over
    bool probes_sent_ = false;       // this connection
    bool probe_unsupported_ = false;  // the server said unknown_op
    std::string beacon_join_id_;  // the lobby the game asked to join
    Clock::time_point beacon_join_at_{};
};

OnlineLobby& Instance() {
    static OnlineLobby lobby;
    return lobby;
}

}  // namespace

void nds_online_start(const NdsOnlineConfig& config) {
    Instance().Start(config);
}
void nds_online_stop() { Instance().Stop(); }
bool nds_online_available() { return Instance().Running(); }
void nds_online_set_enabled(bool enabled) { Instance().SetEnabled(enabled); }
bool nds_online_enabled() { return Instance().Enabled(); }
void nds_online_set_direct(bool direct) { Instance().SetDirect(direct); }
bool nds_online_direct() { return Instance().Direct(); }
void nds_online_set_lobby_name(const std::string& name) {
    Instance().SetLobbyName(name);
}
std::string nds_online_lobby_name() { return Instance().LobbyName(); }
void nds_online_sign_in() { Instance().SignIn(); }
void nds_online_sign_out() { Instance().SignOut(); }
void nds_online_set_browsing(bool browsing) {
    Instance().SetBrowsing(browsing);
}
std::vector<NdsOnlineLobbyRow> nds_online_lobbies() {
    return Instance().Lobbies();
}
void nds_online_join(const std::string& lobby_id) { Instance().Join(lobby_id); }
void nds_online_leave() { Instance().Leave(); }
NdsOnlineStatus nds_online_status() { return Instance().Status(); }
std::shared_ptr<mpnet::IceLink> nds_online_link() { return Instance().Link(); }
uint32_t nds_online_link_epoch() { return Instance().LinkEpoch(); }
