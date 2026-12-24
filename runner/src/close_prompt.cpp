// close_prompt.h's implementation: what a close request is waiting on, and the
// prompt drawn over one screen. Layout and bookkeeping only -- no SDL and no
// input mapping, which stay in the frontend (it maps events to these calls).

#include "close_prompt.h"
#include "chat_overlay.h"  // nds_chat_glyph, for the prompt's text

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

// A glyph's cell, as in chat_overlay.h (a 5 x 7 glyph in it), and the panel's
// own room: its padding, a row's height and the gaps.
constexpr int kCellWidth = 6;
constexpr int kCellHeight = 9;
constexpr int kPad = 5;
constexpr int kRowHeight = 12;
constexpr int kRowGap = 3;
constexpr int kScreenHeight = 192;

// Colours: the game dimmed behind, the panel and its edge, the text on it, and
// the picked row.
constexpr uint32_t kDim = 0x7F000000u;
constexpr uint32_t kPanelBack = 0xF0182030u;
constexpr uint32_t kRowBack = 0xF0242C44u;     // a row's own ground, picked below
constexpr uint32_t kEdge = 0xFFB4C4DCu;
constexpr uint32_t kText = 0xFFFFFFFFu;
constexpr uint32_t kPickedBack = 0xFF4C7CB4u;
constexpr uint32_t kPickedText = 0xFF101830u;

// What a close request is waiting on: nothing (its answer is in), the title's
// confirmation showing, or its quick save running behind one that was answered.
enum class Phase : uint8_t { None = 0, Showing, Saving };

// A title's prompt, which phase the request is in, and what was drawn last.
struct State {
    std::mutex mutex;
    NdsClosePrompt prompt;
    Phase phase = Phase::None;
    int row = 0;  // the highlighted one, NdsCloseRow's order
    NdsCloseResult pending = NdsCloseResult::None;  // an answer not yet taken

    std::vector<NdsClosePromptRect> rects;  // what was drawn last frame
    std::vector<std::pair<NdsCloseRow, NdsClosePromptRect>> bands;
    int layout_width = -1;              // and against which width
    bool second = false;                // the "are you sure" prompt after Quit
    bool load = false;                  // it asks about a slot's load, not a close
    unsigned slot = 0;                  // that slot
    NdsPromptYes yes = nullptr;         // it is a title's own question
    NdsPromptYes no = nullptr;          // and what its no runs
    bool dirty = false;                 // the highlight moved since
    Clock::time_point save_started{};   // when the quick save was asked for
};

State& state() {
    static State s;
    return s;
}

// The badge of a save made while the game plays on (nds_save_badge_show).
struct Badge {
    std::mutex mutex;
    NdsSaveBadge look;
    bool on = false;
    bool stopping = false;          // hidden once `stop_at` is past
    Clock::time_point since{}, stop_at{};
};

Badge& badge() {
    static Badge b;
    return b;
}

// Whether the badge shows now; the caller holds its mutex.
bool BadgeShown(const Badge& b) {
    return b.on && !(b.stopping && Clock::now() >= b.stop_at);
}

std::atomic<NdsClosePrompter> g_prompter{nullptr};
std::atomic<NdsCloseSaveHandler> g_save_handler{nullptr};
std::atomic<NdsLoadPrompter> g_load_prompter{nullptr};
std::atomic<bool> g_ready{false};

// ---- layout -----------------------------------------------------------------

// A line of text as codepoints, one per cell; a wide glyph (chat_overlay.h's
// nds_chat_wide_glyph) takes two, the second kTail.
using Line = std::vector<uint32_t>;
constexpr uint32_t kTail = 0;
constexpr uint32_t kWideSpace = 0x3000;

// `text` (UTF-8) as a line.
Line Decode(const std::string& text) {
    Line out;
    for (size_t i = 0; i < text.size();) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        uint32_t cp = c;
        size_t len = 1;
        if ((c & 0xE0) == 0xC0) { cp = c & 0x1Fu; len = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0Fu; len = 3; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07u; len = 4; }
        if (i + len > text.size()) { cp = c; len = 1; }
        for (size_t k = 1; k < len; ++k)
            cp = (cp << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3Fu);
        out.push_back(cp);
        uint16_t wide[kNdsWideGlyphHeight];
        if (nds_chat_wide_glyph(cp, wide)) out.push_back(kTail);
        i += len;
    }
    return out;
}

bool HasWide(const Line& line) {
    return std::find(line.begin(), line.end(), kTail) != line.end();
}

// The heights the text takes, from whether any of it is wide glyphs.
struct Metrics {
    int cell;   // a line's
    int glyph;  // a glyph's
    int row;    // a button's
};
Metrics MetricsFor(bool wide) {
    return wide ? Metrics{kNdsWideGlyphHeight + 2, kNdsWideGlyphHeight, 16}
                : Metrics{kCellHeight, 7, kRowHeight};
}

// Characters a Japanese line does not start with.
bool NotAtStart(uint32_t cp) {
    for (const uint32_t c : {0x3001u, 0x3002u, 0xFF01u, 0xFF1Fu, 0x2026u, 0x30FCu})
        if (cp == c) return true;
    return false;
}

// Wraps `text` into pieces of at most `columns` cells, breaking at the last
// space of a piece when there is one in its second half (as the chat does).
void Wrap(const Line& text, int columns, std::vector<Line>* pieces) {
    pieces->clear();
    const size_t total = text.size();
    size_t start = 0;
    while (start < total) {
        size_t end = std::min(total, start + static_cast<size_t>(columns));
        if (end < total && text[end] == kTail) --end;
        size_t next = end;
        if (end < total) {
            bool space = false;
            for (size_t k = end; k > start + static_cast<size_t>(columns) / 2; --k)
                if (text[k] == ' ' || text[k] == kWideSpace) {
                    end = k;
                    next = k + 1;
                    if (next < total && text[next] == kTail) ++next;
                    space = true;
                    break;
                }
            // One character goes down with the punctuation after it.
            if (!space && NotAtStart(text[end]) && end > start + 4) {
                end -= text[end - 1] == kTail ? 2 : 1;
                next = end;
            }
        }
        pieces->emplace_back(text.begin() + static_cast<std::ptrdiff_t>(start),
                             text.begin() + static_cast<std::ptrdiff_t>(end));
        start = next;
    }
    if (pieces->empty()) pieces->emplace_back();
}

// The question's lines wrapped to at most `columns` cells each.
void WrapAll(const std::vector<std::string>& lines, int columns,
             std::vector<Line>* out) {
    out->clear();
    for (const std::string& line : lines) {
        std::vector<Line> pieces;
        Wrap(Decode(line), columns, &pieces);
        for (Line& piece : pieces) out->push_back(std::move(piece));
    }
    if (out->empty()) out->emplace_back();
}

int Longest(const std::vector<Line>& lines) {
    size_t length = 0;
    for (const Line& line : lines) length = std::max(length, line.size());
    return static_cast<int>(length);
}

// A glyph row's runs of set pixels as rects; `set(px)` for `width` pixels.
template <typename Set>
void AppendRuns(int width, Set set, uint32_t color, int x, int y,
                std::vector<NdsClosePromptRect>* out) {
    for (int px = 0; px < width;) {
        if (!set(px)) { ++px; continue; }
        int run = 1;
        while (px + run < width && set(px + run)) ++run;
        out->push_back({x + px, y, run, 1, color});
        px += run;
    }
}

// `text`'s pixels as rects, in a line of `m`'s glyph height from `y`.
void AppendText(const Line& text, const Metrics& m, uint32_t color, int x, int y,
                std::vector<NdsClosePromptRect>* out) {
    const int drop = m.glyph > 7 ? 3 : 0;  // the small glyphs on the wide ones' line
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == kTail) continue;
        const int gx = x + static_cast<int>(i) * kCellWidth;
        uint16_t wide[kNdsWideGlyphHeight];
        if (i + 1 < text.size() && text[i + 1] == kTail &&
            nds_chat_wide_glyph(text[i], wide)) {
            for (int gy = 0; gy < kNdsWideGlyphHeight; ++gy)
                AppendRuns(kNdsWideGlyphWidth,
                           [&](int px) { return (wide[gy] >> px & 1) != 0; },
                           color, gx, y + gy, out);
            continue;
        }
        uint8_t rows[8];
        nds_chat_glyph(text[i], rows);
        for (int gy = 0; gy < 7; ++gy)
            AppendRuns(5, [&](int px) { return (rows[gy] & (0x10u >> px)) != 0; },
                       color, gx, y + drop + gy, out);
    }
}

struct Button {
    NdsCloseRow row;
    std::string label;
};

// The rows of buttons, top to bottom: cancel, the yes, and the save one when
// there is one.
std::vector<Button> Buttons(const State& s) {
    // The second prompt swaps the two: the yes on top, the no below.
    if (s.second)
        return {{NdsCloseRow::Confirm, s.prompt.confirm},
                {NdsCloseRow::Cancel, s.prompt.cancel}};
    std::vector<Button> buttons = {{NdsCloseRow::Cancel, s.prompt.cancel},
                                   {NdsCloseRow::Confirm, s.prompt.confirm}};
    if (s.prompt.offer_save && !s.prompt.save.empty())
        buttons.push_back({NdsCloseRow::Save, s.prompt.save});
    return buttons;
}

// The question being asked: the first prompt's, or the second's.
const std::vector<std::string>& Asked(const State& s) {
    return s.second && !s.prompt.again.empty() ? s.prompt.again : s.prompt.lines;
}

// Fills `s.rects` and `s.bands`: the panel and its edge, the question, then its rows.
void Layout(State& s, int width) {
    const int room = std::max(width - 2 * kPad, kCellWidth * 8);

    // The question's lines as wide as the screen allows, then as narrow as they
    // need: what does not fit twice is wrapped again rather than run off it.
    std::vector<Line> lines;
    const std::vector<std::string>& asked = Asked(s);
    WrapAll(asked, room / kCellWidth, &lines);
    int content = Longest(lines) * kCellWidth + 2 * kPad;
    const int limit = std::max(room - 2 * kPad, kCellWidth);
    if (content > limit) {
        WrapAll(asked, limit / kCellWidth, &lines);
        content = std::min(Longest(lines) * kCellWidth + 2 * kPad, limit);
    }

    const std::vector<Button> buttons = Buttons(s);
    bool wide = false;
    for (const Line& line : lines) wide = wide || HasWide(line);
    for (const Button& button : buttons) wide = wide || HasWide(Decode(button.label));
    const Metrics m = MetricsFor(wide);
    const int text_height = static_cast<int>(lines.size()) * m.cell;
    const int panel_width = content + 2 * kPad;
    int height = kPad + text_height + kRowGap;
    for (size_t i = 0; i < buttons.size(); ++i)
        height += (i ? kRowGap : 0) + m.row + kPad;

    const int x = std::max((width - panel_width) / 2, 0);
    const int y = std::max((kScreenHeight - height) / 2, 0);

    s.rects.clear();
    s.bands.clear();
    s.layout_width = width;
    s.dirty = false;
    s.rects.push_back({x, y, panel_width, height, kPanelBack});
    for (const NdsClosePromptRect& edge : {NdsClosePromptRect{x, y, panel_width, 1},
                                           {x, y + height - 1, panel_width, 1},
                                           {x, y, 1, height},
                                           {x + panel_width - 1, y, 1, height}})
        s.rects.push_back({edge.x, edge.y, edge.w, edge.h, kEdge});

    // The question, its wrapped lines in order.
    int pen = y + kPad;
    for (const Line& line : lines) {
        AppendText(line, m, kText, x + kPad, pen, &s.rects);
        pen += m.cell;
    }

    int cursor = y + kPad + text_height + kRowGap;
    for (size_t i = 0; i < buttons.size(); ++i) {
        const bool picked = s.row == static_cast<int>(buttons[i].row);  // a row's own value
        const uint32_t back = picked ? kPickedBack : kRowBack;
        const NdsClosePromptRect band{x + kPad, cursor, panel_width - 2 * kPad,
                                      m.row};
        s.rects.push_back({band.x, band.y, band.w, band.h, back});
        // The label centred on the row, as a menu's entries are.
        const Line label = Decode(buttons[i].label);
        const int pen = band.x +
            std::max((band.w - static_cast<int>(label.size()) * kCellWidth) / 2, 1);
        AppendText(label, m, picked ? kPickedText : kText,
                   pen, cursor + (m.row - m.glyph) / 2, &s.rects);
        s.bands.push_back({buttons[i].row, band});
        cursor += m.row + (i + 1 < buttons.size() ? kRowGap : 0);
    }
}

// While the quick save runs: a small panel with a spinner
// (eight squares round a ring, one bright with a tail) and the label. Redrawn
// every frame, as it moves.
long long ms_since(const State& s) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               Clock::now() - s.save_started).count();
}

// The frame of a looping animation `ms` after it started.
const NdsCloseFrame* FrameAt(const std::vector<NdsCloseFrame>& frames, long long ms) {
    long long total = 0;
    for (const NdsCloseFrame& f : frames) total += std::max(f.ms, 1);
    long long at = ms % std::max(total, 1LL);
    for (const NdsCloseFrame& f : frames) {
        if (at < std::max(f.ms, 1)) return &f;
        at -= std::max(f.ms, 1);
    }
    return &frames.back();
}

// The badge: the animation alone in the bottom-right corner, the game left as
// it is around it. Redrawn every frame, as it moves.
constexpr int kBadgeMargin = 6;

void LayoutBadge(const Badge& b, int width, std::vector<NdsClosePromptRect>* out) {
    out->clear();
    const NdsSaveBadge& look = b.look;
    if (look.frames.empty() || look.frame_w <= 0 || look.frame_h <= 0) return;
    const int scale = std::max(look.frame_scale, 1);
    const int x = std::max(width - look.frame_w * scale - kBadgeMargin, 0);
    const int y = std::max(kScreenHeight - look.frame_h * scale - kBadgeMargin, 0);
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             Clock::now() - b.since).count();
    const NdsCloseFrame* shown = FrameAt(look.frames, ms);
    for (const NdsClosePromptRect& r : shown->rects)
        out->push_back({x + r.x * scale, y + r.y * scale, r.w * scale, r.h * scale, r.argb});
}

void LayoutSaving(const State& s, int width, std::vector<NdsClosePromptRect>* out) {
    const Line label = Decode(s.prompt.saving.empty() ? "Saving..." : s.prompt.saving);
    const Metrics m = MetricsFor(HasWide(label));
    const bool anim = !s.prompt.frames.empty() && s.prompt.frame_w > 0 && s.prompt.frame_h > 0;
    const int scale = std::max(s.prompt.frame_scale, 1);
    const int text_w = std::max(static_cast<int>(label.size()) * kCellWidth,
                                anim ? s.prompt.frame_w * scale : 0);
    const int spinner = anim ? s.prompt.frame_h * scale : 20;
    const int panel_w = std::max(text_w, spinner) + 4 * kPad;
    const int panel_h = kPad * 3 + spinner + m.cell;
    const int x = std::max((width - panel_w) / 2, 0);
    const int y = std::max((kScreenHeight - panel_h) / 2, 0);
    out->push_back({x, y, panel_w, panel_h, kPanelBack});
    for (const NdsClosePromptRect& edge : {NdsClosePromptRect{x, y, panel_w, 1},
                                           {x, y + panel_h - 1, panel_w, 1},
                                           {x, y, 1, panel_h},
                                           {x + panel_w - 1, y, 1, panel_h}})
        out->push_back({edge.x, edge.y, edge.w, edge.h, kEdge});

    if (anim) {
        const NdsCloseFrame* shown = FrameAt(s.prompt.frames, ms_since(s));
        const int ox = x + (panel_w - s.prompt.frame_w * scale) / 2, oy = y + kPad;
        for (const NdsClosePromptRect& r : shown->rects)
            out->push_back({ox + r.x * scale, oy + r.y * scale, r.w * scale, r.h * scale, r.argb});
        AppendText(label, m, kText, x + (panel_w - text_w) / 2, y + panel_h - kPad - m.glyph, out);
        return;
    }

    static const int kDx[8] = {0, 1, 1, 1, 0, -1, -1, -1};
    static const int kDy[8] = {-1, -1, 0, 1, 1, 1, 0, -1};
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             Clock::now() - s.save_started).count();
    const int head = static_cast<int>((ms / 90) % 8);
    const int cx = x + panel_w / 2, cy = y + kPad + spinner / 2;
    for (int i = 0; i < 8; ++i) {
        const int behind = (head - i + 8) % 8;  // 0 = the head, then its tail
        const uint32_t shade[4] = {0xFFFFFFFFu, 0xFFB4C4DCu, 0xFF6C84A8u, 0xFF3C4C6Cu};
        const uint32_t color = behind < 3 ? shade[behind] : shade[3];
        out->push_back({cx + kDx[i] * 7 - 2, cy + kDy[i] * 7 - 2, 4, 4, color});
    }
    AppendText(label, m, kText, x + (panel_w - text_w) / 2, y + panel_h - kPad - m.glyph, out);
}

// Moves the highlight `delta` rows, wrapping (a list of one stays where it is).
void Move(State& s, int delta) {
    const std::vector<Button> buttons = Buttons(s);
    if (buttons.empty()) return;
    const int n = static_cast<int>(buttons.size());
    int at = 0;
    for (int i = 0; i < n; ++i)
        if (static_cast<int>(buttons[static_cast<size_t>(i)].row) == s.row) at = i;
    s.row = static_cast<int>(buttons[static_cast<size_t>(((at + delta) % n + n) % n)].row);
}

}  // namespace

void nds_close_prompt_set(NdsClosePrompter prompter) {
    g_prompter.store(prompter, std::memory_order_release);
}

void nds_close_prompt_set_save(NdsCloseSaveHandler save) {
    g_save_handler.store(save, std::memory_order_release);
}

void nds_close_prompt_set_load(NdsLoadPrompter prompter) {
    g_load_prompter.store(prompter, std::memory_order_release);
}

bool nds_close_prompt_begin_load(unsigned slot) {
    const NdsLoadPrompter prompter =
        g_load_prompter.load(std::memory_order_acquire);
    if (!prompter) return false;

    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.phase != Phase::None) return true;  // one at a time
    s.prompt = {};
    s.row = 0;
    s.second = false;
    if (!prompter(slot, &s.prompt)) return false;
    if (s.prompt.lines.empty()) s.prompt.lines.push_back("Load this state?");
    if (s.prompt.confirm.empty()) s.prompt.confirm = "Yes";
    if (s.prompt.cancel.empty()) s.prompt.cancel = "No";
    s.prompt.offer_save = false;
    s.load = true;
    s.yes = nullptr;
    s.slot = slot;
    s.dirty = true;
    s.phase = Phase::Showing;
    std::fprintf(stderr, "[load] prompt shown for slot %u\n", slot);
    return true;
}

bool nds_close_prompt_ask(const NdsClosePrompt& prompt, NdsPromptYes yes,
                          NdsPromptYes no) {
    if (!yes || prompt.lines.empty()) return false;
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.phase != Phase::None || s.pending != NdsCloseResult::None) return false;
    s.prompt = prompt;
    if (s.prompt.confirm.empty()) s.prompt.confirm = "Yes";
    if (s.prompt.cancel.empty()) s.prompt.cancel = "No";
    s.prompt.offer_save = false;
    s.row = static_cast<int>(NdsCloseRow::Cancel);
    s.second = false;
    s.load = false;
    s.yes = yes;
    s.no = no;
    s.dirty = true;
    s.bands.clear();  // a tap before the first drawing hits no old row
    s.phase = Phase::Showing;
    std::fprintf(stderr, "[ask] prompt shown\n");
    return true;
}

unsigned nds_close_prompt_slot() {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.slot;
}

// Back to the first question, asked again and without the save's row. The
// caller holds the mutex.
static void AskWithoutSave(State& s) {
    const NdsClosePrompter prompter = g_prompter.load(std::memory_order_acquire);
    NdsClosePrompt prompt;
    if (prompter && prompter(&prompt) && !prompt.lines.empty()) {
        if (prompt.confirm.empty()) prompt.confirm = s.prompt.confirm;
        if (prompt.cancel.empty()) prompt.cancel = s.prompt.cancel;
        s.prompt = std::move(prompt);
    }
    s.prompt.offer_save = false;
    s.row = static_cast<int>(NdsCloseRow::Cancel);
    s.second = false;
    s.dirty = true;
    s.bands.clear();  // a tap before the next drawing hits no old row
    s.phase = Phase::Showing;
}

void nds_close_prompt_withdraw_save() {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.phase != Phase::Showing || s.load || !s.prompt.offer_save) return;
    std::fprintf(stderr, "[close] quick save no longer available\n");
    AskWithoutSave(s);
}

void nds_close_prompt_save_refused() {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.phase != Phase::Saving) return;
    std::fprintf(stderr, "[close] quick save refused, asking again\n");
    AskWithoutSave(s);
}

bool nds_close_prompt_begin() {
    const NdsClosePrompter prompter =
        g_prompter.load(std::memory_order_acquire);
    if (!prompter) return false;

    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    // One at a time, but a close takes the place of a load's or a title's question.
    if (s.phase != Phase::None && !s.load && !s.yes) return true;
    s.load = false;
    s.yes = nullptr;
    s.dirty = true;
    s.prompt = {};
    s.row = 0;
    s.second = false;
    if (!prompter(&s.prompt)) {
        s.phase = Phase::None;
        return false;
    }
    if (s.prompt.lines.empty()) s.prompt.lines.push_back("Quit the game?");
    if (s.prompt.confirm.empty()) s.prompt.confirm = "Yes";
    if (s.prompt.cancel.empty()) s.prompt.cancel = "No";
    s.phase = Phase::Showing;
    std::fprintf(stderr, "[close] prompt shown, quick save %s\n",
                 s.prompt.offer_save ? "offered" : "not available");
    return true;
}

bool nds_close_prompt_active() {
    const State& s = state();
    return s.phase == Phase::Showing || s.phase == Phase::Saving;
}

void nds_close_prompt_rects(int width, int top, int bottom,
                            std::vector<NdsClosePromptRect>* out) {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    const NdsClosePromptRect dim{0, top, width, bottom - top, kDim};
    if (s.phase == Phase::Saving) {
        out->assign(1, dim);
        LayoutSaving(s, width, out);
        return;
    }
    if (s.phase != Phase::Showing) {
        Badge& b = badge();
        std::lock_guard<std::mutex> badge_lock(b.mutex);
        if (BadgeShown(b)) LayoutBadge(b, width, out);
        return;
    }
    if (width != s.layout_width || s.dirty || s.rects.empty()) Layout(s, width);
    out->assign(1, dim);
    out->insert(out->end(), s.rects.begin(), s.rects.end());
}

int nds_close_prompt_row_at(int width, int x, int y) {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.phase != Phase::Showing || width != s.layout_width) return -1;
    for (const std::pair<NdsCloseRow, NdsClosePromptRect>& band : s.bands) {
        const NdsClosePromptRect& r = band.second;
        if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h)
            return static_cast<int>(band.first);
    }
    return -1;
}

// The answer to a close request, with its logging. `row` is what was chosen:
// cancel turns it away, and the others close, after a quick save when there is
// one to make (the phase then says so, and nothing else happens until
// nds_close_prompt_ready or the timeout).
namespace {
void Take(State& s, NdsCloseRow row) {
    if (row == NdsCloseRow::Cancel || (!s.prompt.offer_save && row == NdsCloseRow::Save)) {
        s.phase = Phase::None;
        std::fprintf(stderr, "[%s] cancelled\n", 
                     s.yes ? "ask" : s.load ? "load" : "close");
        const NdsPromptYes no = s.yes ? s.no : nullptr;
        s.yes = nullptr;
        if (no) no();
        return;  // the game carries on
    }

    if (s.yes) {  // asked once
        s.phase = Phase::None;
        std::fprintf(stderr, "[ask] confirmed\n");
        std::exchange(s.yes, nullptr)();
        return;
    }

    if (s.load) {  // asked once
        s.phase = Phase::None;
        s.pending = NdsCloseResult::Load;
        return;
    }

    // Quit, whether or not a save was offered: once more, with the options
    // swapped, before everything is thrown away.
    if (row == NdsCloseRow::Confirm && !s.second) {
        s.second = true;
        s.row = static_cast<int>(NdsCloseRow::Cancel);  // the safe one is picked
        s.dirty = true;
        return;
    }

    if (row == NdsCloseRow::Save) {
        // A save to make before closing: the title does it and says when. The
        // phase keeps the prompt out of the way while that runs.
        s.phase = Phase::Saving;
        s.save_started = Clock::now();
        g_ready.store(false, std::memory_order_release);
        const NdsCloseSaveHandler save =
            g_save_handler.load(std::memory_order_acquire);
        if (!save) {
            // Nothing was registered to quick save with: close anyway.
            std::fprintf(stderr, "[close] no quick save registered, quitting\n");
            s.phase = Phase::None;
            s.pending = NdsCloseResult::Close;
            return;
        }
        std::fprintf(stderr, "[close] quick save started\n");
        save();
        return;
    }

    s.phase = Phase::None;
    std::fprintf(stderr, "[close] quitting without a quick save\n");
    s.pending = NdsCloseResult::Close;
}
}  // namespace

void nds_close_prompt_press(NdsCloseRow row) {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.phase != Phase::Showing) return;  // a tap while a save runs is nothing
    Take(s, row);
}

void nds_close_prompt_hover(NdsCloseRow row) {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.phase != Phase::Showing || s.row == static_cast<int>(row)) return;
    s.row = static_cast<int>(row);
    s.dirty = true;
}

void nds_close_prompt_input(NdsCloseInput input) {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.phase != Phase::Showing) return;

    switch (input) {
        case NdsCloseInput::Up: Move(s, -1); s.dirty = true; break;
        case NdsCloseInput::Down: Move(s, 1); s.dirty = true; break;
        case NdsCloseInput::Cancel: Take(s, NdsCloseRow::Cancel); break;
        case NdsCloseInput::Confirm: {
            Take(s, static_cast<NdsCloseRow>(s.row));
            break;
        }
    }
}

NdsCloseResult nds_close_prompt_result() {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.phase == Phase::None) {
        const NdsCloseResult answer = s.pending;
        s.pending = NdsCloseResult::None;
        return answer;
    }

    if (s.phase == Phase::Showing) return NdsCloseResult::None;

    // Saving: done when the title says so, or after its own time out.
    const bool ready = g_ready.load(std::memory_order_acquire);
    const bool timed_out = Clock::now() - s.save_started >=
                           std::chrono::milliseconds(kNdsClosePromptSaveTimeoutMs);
    if (!ready && !timed_out) return NdsCloseResult::None;
    s.phase = Phase::None;
    s.pending = NdsCloseResult::None;
    std::fprintf(stderr, "[close] quick save %s after %lld ms, quitting\n",
                 ready ? "done" : "timed out", ms_since(s));
    return NdsCloseResult::Close;
}

void nds_close_prompt_ready() {
    g_ready.store(true, std::memory_order_release);
}

void nds_save_badge_show(const NdsSaveBadge& look) {
    Badge& b = badge();
    std::lock_guard<std::mutex> lock(b.mutex);
    b.look = look;
    if (!BadgeShown(b)) b.since = Clock::now();
    b.on = true;
    b.stopping = false;
}

void nds_save_badge_hide() {
    Badge& b = badge();
    std::lock_guard<std::mutex> lock(b.mutex);
    if (!b.on || b.stopping) return;
    b.stopping = true;
    b.stop_at = std::max(Clock::now(),
                         b.since + std::chrono::milliseconds(kNdsSaveBadgeMinMs));
}

bool nds_close_prompt_drawing() {
    if (nds_close_prompt_active()) return true;
    Badge& b = badge();
    std::lock_guard<std::mutex> lock(b.mutex);
    if (b.on && !BadgeShown(b)) b.on = false;
    return b.on;
}