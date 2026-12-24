// netplay_chat.h -- text chat between the players of a local wireless
// session.
//
// Two paths feed one list of lines:
//  - Members of the online lobby this runner sits in: the lobby server's
//    room chat (op "chat", net/online_lobby.cpp). The server masks the
//    line, gives it an id (`mid`, what a moderation report names) and
//    relays it to everyone in the room, the sender included, so the
//    sender's own line comes back that way.
//  - Runners on the LAN: a chat frame on the local wireless transport
//    (wifi_net.cpp), reliable, to the peers of this radio session (same
//    BSSID). No server: every receiver masks the line on arrival
//    (recomp-net chat_filter.h, online builds), and the sender lists its
//    own line at once. A chat frame that comes over the online link is
//    dropped, since those members get the line from the server.
//
// Lines are single-line UTF-8, control characters removed, at most
// kNdsChatTextMax bytes (the server's own limit is 240 characters).
//
// Every function here is safe to call from any thread.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

constexpr size_t kNdsChatTextMax = 240;  // bytes
constexpr size_t kNdsChatNameMax = 32;   // bytes
// Lines kept for the UI; older ones are dropped.
constexpr size_t kNdsChatKeep = 64;

enum class NdsChatSource : uint8_t {
    Lan,     // a LAN runner, through the transport
    Online,  // a lobby member, through the server
    System,  // the runner itself (an error from the server, ...)
};

struct NdsChatLine {
    uint64_t id = 0;  // increasing from 1, local to this runner
    NdsChatSource source = NdsChatSource::System;
    bool self = false;  // this runner's own line
    std::string from;   // display name, empty for System
    std::string text;   // masked
    std::string mid;    // the server's id, Online lines only
    int64_t at_ms = 0;  // when listed, steady_clock milliseconds
    int64_t show_ms = 10000;  // how long it shows while the chat is closed
};

enum class NdsChatSendResult : uint8_t {
    Sent,
    Empty,    // nothing left after cleaning
    NoOne,    // neither in an online room nor with LAN peers in session
};

// Sends a line to everyone in this session, by whichever paths reach them.
NdsChatSendResult nds_netplay_chat_send(const std::string& text);

// Lines with an id above `after`, oldest first.
std::vector<NdsChatLine> nds_netplay_chat_since(uint64_t after);
// The newest line's id, 0 for none yet.
uint64_t nds_netplay_chat_last_id();
void nds_netplay_chat_clear();

// The name LAN peers see: the name set here (the title's player, e.g. the
// hero), else the Discord handle when signed in, else "Player". Online
// lines carry the name the server knows (the Discord handle).
void nds_netplay_chat_set_name(const std::string& name);
std::string nds_netplay_chat_name();
// The same name without the "Player" fallback: empty while neither the
// title nor a signed-in account has given one.
std::string nds_netplay_chat_known_name();

// True when a line would reach somebody now, and the game is not in tag
// mode.
bool nds_netplay_chat_reachable();

// The title's own text entry: the title registers a function the runner
// calls (from any thread) on a long press of the chat's Start or button,
// and on Start or the send button while the entry is up. While the entry
// is up it sends what was typed; otherwise it asks the game to show the
// entry. False when it did neither, so the runner opens its own chat input
// instead. The title sends with nds_netplay_chat_send.
using NdsChatGameKeyboard = bool (*)();
void nds_netplay_chat_set_game_keyboard(NdsChatGameKeyboard start);
bool nds_netplay_chat_game_keyboard_start();

// ---- for the transports ----------------------------------------------------

// Removes control characters, folds the line to one, trims spaces and cuts
// it at `max_bytes` on a character boundary.
std::string nds_netplay_chat_clean(const std::string& text, size_t max_bytes);

// A received line: cleaned and masked, then listed with the next id.
void nds_netplay_chat_push(NdsChatLine line);

// wifi_net.cpp, on the emulation thread: how many LAN peers the session
// has now (0 with the radio off or without a BSSID), and the lines to send
// them. Lines queued while nobody was there are not kept.
void nds_netplay_chat_set_lan_peers(int count);
bool nds_netplay_chat_take_lan(std::string* from, std::string* text);

// wifi_net.cpp, on the emulation thread: the game sent a tag-mode beacon
// (NdsNetplayHostInfo::tag). Nobody chats while the game swaps data with
// whoever passes by, so the chat is unreachable until a while after the
// last one (it turns host only by turns).
void nds_netplay_chat_note_tag_mode();

// online_lobby.cpp, on its thread: whether it sits in a room it can chat
// in, and the lines to send there.
void nds_netplay_chat_set_online_room(bool in_room);
bool nds_netplay_chat_take_online(std::string* text);
