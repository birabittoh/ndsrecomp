// close_prompt.h -- a title can be asked whether it wants to close, and answer
// with its own confirmation instead of the game going straight out.
//
// The frontend intercepts what asks for a close (the window's close button,
// SDL_QUIT, Alt+F4) and hands it here once: if a title registered a prompt
// (nds_close_prompt_set), it fills one in when asked, the frontend draws it
// over the game and takes the choice itself. Nothing of the prompt reaches the
// guest until the title's own code runs again, so showing it cannot change what
// the game does underneath: the game keeps playing behind it. When the answer
// is yes the game goes out as if its window had been closed (pending saves
// written first); no cancels that.
//
// A prompt that offers a quick save asks the title for one before closing
// (nds_close_prompt_set_save): the title's own code saves and says when it is
// done with nds_close_prompt_ready, or the frontend gives up after
// kNdsClosePromptSaveTimeoutMs and closes anyway. It draws nothing while that
// runs, so a slow save shows as the game still being there.
//
// A title with no prompt registered gets no dialog at all, as before: the close
// closes it. That is every runner but one built for a game that has this.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

// One filled rectangle of the prompt, over one screen in its DS pixels (the
// chat overlay and the touch buttons are laid out the same way).
struct NdsClosePromptRect {
    int x = 0, y = 0, w = 0, h = 0;  // DS pixels
    uint32_t argb = 0;
};

// One frame of a title's own "saving" animation: filled rectangles in the
// frame's own pixels (0, 0 = its top left), shown for `ms`.
struct NdsCloseFrame {
    int ms = 100;
    std::vector<NdsClosePromptRect> rects;
};

// What a title answers with. The labels are English: a title translates them
// (its own text, its language) before filling the prompt in. An empty one falls
// back to the frontend's ("Quit the game?", "Yes", "No").
struct NdsClosePrompt {
    std::vector<std::string> lines;  // the question, one line each (wrapped to fit)
    std::string confirm;     // the row that answers yes
    std::string cancel;      // the row that answers no
    bool offer_save = false;  // a third row between them: save, then close
    std::vector<std::string> again;  // the second question, after Quit when a save was offered
    std::string save;        // its label ("Quick save")
    std::string saving;      // shown with a spinner while it runs ("Saving...")
    // Instead of the spinner: an animation of the title's, `frame_w` x
    // `frame_h` pixels drawn `frame_scale` times as large, looping.
    std::vector<NdsCloseFrame> frames;
    int frame_w = 0, frame_h = 0, frame_scale = 1;
};

// A title's prompt: true to fill `prompt` and show it, false to close now.
using NdsClosePrompter = bool (*)(NdsClosePrompt* prompt);

// Runs when the player chose to quick save first (before closing). Do the work
// the game can, then nds_close_prompt_ready(); anything at all works too --
// what is not done by kNdsClosePromptSaveTimeoutMs later simply closes.
using NdsCloseSaveHandler = void (*)();

// A title's confirmation before a savestate slot (1-based, as its F key) is
// loaded: true to fill `prompt` (lines, confirm, cancel) and show it, false to
// load at once. With none registered a slot loads at once.
using NdsLoadPrompter = bool (*)(unsigned slot, NdsClosePrompt* prompt);
void nds_close_prompt_set_load(NdsLoadPrompter prompter);

// A slot's load was asked for: true when the confirmation is up (the caller
// loads on NdsCloseResult::Load, the slot from nds_close_prompt_slot), false
// when it should load now. A close asked for meanwhile takes its place.
bool nds_close_prompt_begin_load(unsigned slot);
unsigned nds_close_prompt_slot();

// A title's own yes or no question, from any of its threads: `prompt`'s lines,
// confirm and cancel over the game, which plays on behind it as for a close.
// `yes` runs once if the player confirms, on the frontend's thread, and must not
// call back into this file; `no`, if there is one, the same when the player says
// no. False when another prompt is up: nothing is asked. A close asked for
// meanwhile takes its place: neither runs.
using NdsPromptYes = void (*)();
bool nds_close_prompt_ask(const NdsClosePrompt& prompt, NdsPromptYes yes,
                          NdsPromptYes no = nullptr);

// Registers a title's prompt and its quick save (static initializers, like a
// setting or a touch button; null clears). Safe from any thread.
void nds_close_prompt_set(NdsClosePrompter prompter);
void nds_close_prompt_set_save(NdsCloseSaveHandler save);

// The rows of buttons, top to bottom: cancel, the yes, and the save one when
// there is one -- NdsCloseRow's own order, so an index is a row.
enum class NdsCloseRow : uint8_t { Cancel = 0, Confirm, Save };

// What a key or a pad did (left and right are the same as up and down: a menu
// has no use for them here).
enum class NdsCloseInput { Confirm, Cancel, Up, Down };

// A close was requested. Asks the title what to show: true when a prompt is up
// and the game must keep running; false when it should close now, with no
// dialog at all. The caller closes from nds_close_prompt_result().
bool nds_close_prompt_begin();

// Whether a prompt is up or a quick save runs behind one that was answered:
// draw the prompt then, and swallow the input that would otherwise reach the
// game (the frontend decides which).
bool nds_close_prompt_active();

// The prompt's rects over a `width`-wide screen in DS pixels, drawn in order
// (empty when there is nothing to show), and the row at a point of it (-1 when
// none): taps on a row take it. `top` and `bottom` are the lines the dimmed
// background spans, beyond the screen's own 0 and 192 where the window is
// taller; the panel stays in the middle of the screen.
void nds_close_prompt_rects(int width, int top, int bottom,
                            std::vector<NdsClosePromptRect>* out);
int nds_close_prompt_row_at(int width, int x, int y);

// The player's answer: a key or a pad press (`Up`/`Down` move the highlight),
// or a tap on a drawn row.
void nds_close_prompt_input(NdsCloseInput input);
void nds_close_prompt_press(NdsCloseRow row);
// The pointer is over a row: the highlight goes there.
void nds_close_prompt_hover(NdsCloseRow row);

// What the loop does next, and clears it: none while a prompt is up, cancel
// when he turned it away, close when he answered yes -- after the quick save,
// if one was asked for.
enum class NdsCloseResult { None = 0, Cancel, Close, Load };
NdsCloseResult nds_close_prompt_result();

// For a title's thread: its quick save is done, whatever it took and whether
// that went well. Only answers a prompt that offered one.
void nds_close_prompt_ready();

constexpr int kNdsClosePromptSaveTimeoutMs = 10000;

// For a title's thread, when the quick save is no longer possible (the game
// plays on behind the prompt): a prompt still showing one asks the title again
// what to show, and drops the save's row whatever it answers. Nothing when no
// prompt offers one, or once the save was chosen.
void nds_close_prompt_withdraw_save();
// The quick save chosen was not made: nothing closes, and the question comes
// back without it, as above.
void nds_close_prompt_save_refused();

// A save the title makes on its own while the game plays on (an autosave):
// its saving animation alone (no panel) in the bottom-right corner of the
// prompt's screen, with nothing dimmed and no input taken. A prompt, when one is up,
// is drawn instead. Shown from nds_save_badge_show until nds_save_badge_hide,
// and for at least kNdsSaveBadgeMinMs so a quick save does not just flicker.
// Any thread.
struct NdsSaveBadge {
    std::vector<NdsCloseFrame> frames;  // as NdsClosePrompt's
    int frame_w = 0, frame_h = 0, frame_scale = 1;
};
void nds_save_badge_show(const NdsSaveBadge& badge);
void nds_save_badge_hide();

constexpr int kNdsSaveBadgeMinMs = 1500;

// Whether anything of this file draws this frame (a prompt, the save behind
// one, or the badge): the frontend sets up its overlay for it then.
bool nds_close_prompt_drawing();