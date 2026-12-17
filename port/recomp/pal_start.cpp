// Start mode (FNV_START=quick): begin a new game outside Doc Mitchell's house with the default character, as if the
// player had taken every default in the opening.
//
// It works through the game's own console path. MenuConsole's "run a line" branch (0x0071c7fc in ConsoleManager::Idle)
// builds a Script on the stack, sets its text and compiles and runs it with the console's ScriptCompiler. This file
// makes the same calls from the main thread, from the keyboard poll (pal_input.cpp), outside rendering:
//   1. Once the main menu has been up for a moment (the start menu exists and the player is in no cell),
//      `coc GSDocMitchellHouse`. From the main menu that starts a fresh game in Doc's house, as New Game does.
//   2. Once the player has been in the world for a moment, the script lines the opening (quest VCG01, FalloutNV.esm)
//      would have run by the time the player walks out of the door:
//      - stage 200 and VGenericTimer event 3: VCG01 done, VMQ01/VCG04 started, VCG02 at stage 5, 8 AM;
//      - default tag skills: VCG01TestSCRIPT's picks with no quiz answers, Guns, Speech and Sneak;
//      - Doc's farewell dialogue:
//        - INFO 001057e4: the Pip-Boy, equipped. The new player already carries it equipped (checked), so only
//          ResetPipBoyManager runs; removing and re-adding the equipped Pip-Boy hung the main thread;
//        - INFO 001057e8: the Courier's note, 4 stimpaks, 18 caps, 6 lockpicks, and a 9mm pistol with 60 rounds
//          (the Guns-tagged branch);
//        - INFO 001057e7: the front door made usable, controls restored, casual mode (the hardcore prompt's
//          default);
//      - the opening's player package and image-space effects removed.
//   3. The player goes out the front door: `player.moveto` the exterior door (GSDocMitchellHouseIntDoorREF's teleport
//      target, 00103e69), which loads the exterior. Once the player is in the new cell, setpos/setangle put them
//      exactly where the door's teleport (XTEL) leads, on Doc's porch.
// The defaults: the name Courier, a male with the default face, SPECIAL 5 each, and no traits.
//
// Base forms and quests are named by form ID: the runtime keeps editor IDs only for references, so the console
// answers "Item 'VCG01' not found" for names (checked in this build). Form IDs come from FalloutNV.esm.
#include "pal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <string>

namespace {
// addresses in Fallout3.exe 1.7.0.3 (GOG), from f3_decomp's units.json symbols (FO3 port). 0 = not found yet: the
// console path (run_line) then refuses, so FNV_START=quick and FNV_CONSOLE do nothing until they are filled in.
// FNV 1.4.0.525 values, for reference: player 0x011dea3c, StartMenu 0x011daac0, parentCell +0x40, console 0x0071b160,
// Script ctor 0x005aa0f0 / dtor 0x005aa1a0, NotifySaveLoadGameOfFormChange 0x00484490, SetText 0x005abe50,
// CompileScriptText 0x005ac400.
const uint32_t kPlayer = 0x0107a104;            // PlayerCharacter* g_thePlayer
const uint32_t kStartMenu = 0x010770ac;         // StartMenu* (exists while the main or pause menu is up)
const uint32_t kRefParentCell = 0x3c;           // TESObjectREFR::parentCell (FO3: baseForm 0x1c, so 4 lower than FNV)
const uint32_t kConsoleInstance = 0x0062b5d0;   // ConsoleManager::Instance(bool create), cdecl
const uint32_t kScriptCtor = 0x00517010;        // Script::Script()                (thiscall)
const uint32_t kScriptDtor = 0x00519960;        // Script::~Script()
const uint32_t kFormChanged = 0x004553b0;       // TESForm::NotifySaveLoadGameOfFormChange() (decomp: on Script)
const uint32_t kScriptSetText = 0;              // Script::SetText(const char*): FO3 address not found yet
const uint32_t kScriptCompile = 0;              // Script::CompileScriptText(...): FO3 address not found yet
const uint32_t kCompilerSystemWindow = 1;       // the console's compiler name

const char* const kStartCell = "coc GSDocMitchellHouse";
const char* const kAfterDocsHouse[] = {
    "SetPlayerTagSkill Guns 0",
    "SetPlayerTagSkill Speech 1",
    "SetPlayerTagSkill Sneak 2",
    "SetStage 00104C1C 200",                          // VCG01
    "SetStage 0010A214 5",                            // VCG02
    "player.removescriptpackage",
    "RemoveImageSpaceModifier 00120E95",              // VCG01FadeInFromBlackISFX
    "RemoveImageSpaceModifier 00120E96",              // VCG01PlayerStrainISFX
    "EnablePlayerControls 1 1 1 1 1 1 1",
    "GSDocMitchellHouseIntDoorREF.SetDestroyed 0",
    "ResetPipBoyManager",
    "AddNote 00105BCD",                               // VMQ01CourierNote
    "player.additem 00015169 4 1",                    // Stimpak
    "player.additem 0000000F 18 1",                   // Caps001
    "player.additem 0000000A 6 1",                    // Lockpick
    "player.additem 000E3982 1 1",                    // CondNV9mmPistolLoot
    "player.additem 00096BDF 60 1",                   // Ammo9mm75
    "SetHardcore 0",
    "player.moveto 00103E69",
};
const char* const kOnPorch[] = {
    "player.setpos x -73162.9",
    "player.setpos y 1312.4",
    "player.setpos z 8686.4",
    "player.setangle z 72.8",
};

enum State { kOff, kWaitMenu, kWaitWorld, kWaitOutside, kDone };
State g_state = kOff;
uint32_t g_house_cell;
std::chrono::steady_clock::time_point g_since;
bool g_timing;

// true once `cond` has held for `ms` without a break
bool held(bool cond, int ms)
{
    auto now = std::chrono::steady_clock::now();
    if (!cond) { g_timing = false; return false; }
    if (!g_timing) { g_timing = true; g_since = now; }
    return std::chrono::duration_cast<std::chrono::milliseconds>(now - g_since).count() >= ms;
}

uint32_t this_call(FnvCpu& s, uint32_t fn, uint32_t self, const uint32_t* args, int n)
{
    s.ecx = self;
    return fnv_guest_call(s, fn, args, n);
}

// one console line, run the way the console runs it
void run_line(FnvCpu& s, const char* line)
{
    if (!kScriptSetText || !kScriptCompile)              // FO3 port: console path not mapped yet
    {
        fnv_host_log((std::string("[start] console not mapped for FO3, skipped: ") + line + "\n").c_str());
        return;
    }
    uint32_t a1 = 1;
    uint32_t console = fnv_guest_call(s, kConsoleInstance, &a1, 1);
    if (!console || !M32(console)) { fnv_host_log("[start] no console\n"); return; }
    uint32_t compiler = M32(console);                                  // ConsoleManager::m_pScriptCompiler
    uint32_t t = fnv_galloc((uint32_t)strlen(line) + 1, true);
    strcpy(gbuf(t), line);
    uint32_t script = fnv_galloc(0x200, true);           // Script (0x54 bytes) with room to spare
    this_call(s, kScriptCtor, script, nullptr, 0);
    this_call(s, kFormChanged, script, nullptr, 0);
    this_call(s, kScriptSetText, script, &t, 1);
    uint32_t c[3] = {compiler, kCompilerSystemWindow, 0};               // no selected reference
    this_call(s, kScriptCompile, script, c, 3);
    this_call(s, kScriptDtor, script, nullptr, 0);
    fnv_gfree(script);
    fnv_gfree(t);
    fnv_host_log((std::string("[start] ") + line + "\n").c_str());
}

// ---- text from the software keyboard ------------------------------------------------------------------------------
// The Switch host opens the console's keyboard while the game's text edit dialog is up (TextEditMenu* at 0x01077404,
// host_window_switch.cpp) and hands the text here. It is delivered as the key events a physical keyboard would send,
// one event per input poll, so the game's own text field does the editing: its length limit, its validation and its
// display update all stay in the game. The field is TextEditMenu::m_editor at +0x34 (0x0068cbb0 and 0x0068ce20 read it
// there); Home and Delete clear it first, so the keyboard's text replaces the old one.
std::mutex g_text_mx;
std::string g_text_result;              // the keyboard's text, waiting for the game thread
bool g_text_ready = false;
std::atomic<bool> g_text_busy{false};    // it is being delivered (or waits for the next poll)

struct TextStep { uint8_t dik; bool down; };
std::deque<TextStep> g_text_steps;
bool g_text_held[256];                  // keys this delivery pressed and has not released yet

struct CharKey { uint8_t dik; bool shift; };

// One code point of the keyboard's UTF-8 text (a broken sequence reads as '?').
uint32_t utf8_next(const std::string& t, size_t& i)
{
    const unsigned char c = (unsigned char)t[i++];
    int more = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : -1;
    if (more < 0) return '?';
    uint32_t cp = more == 0 ? c : c & (0x3f >> more);
    for (int n = 0; n < more; ++n)
    {
        if (i >= t.size() || ((unsigned char)t[i] & 0xc0) != 0x80) return '?';
        cp = (cp << 6) | ((unsigned char)t[i++] & 0x3f);
    }
    return cp;
}

// Latin letters and punctuation with diacritics become their plain ASCII base: the game's text field takes
// single-byte characters and the US key table has no dead keys, so "João" can only be typed as "Joao".
char fold_latin(uint32_t cp)
{
    switch (cp)
    {
    case 0xC0: case 0xC1: case 0xC2: case 0xC3: case 0xC4: case 0xC5: case 0x100: case 0x102: case 0x104: return 'a';
    case 0xC7: case 0x106: case 0x10C: return 'c';
    case 0xC8: case 0xC9: case 0xCA: case 0xCB: case 0x112: case 0x11A: return 'e';
    case 0xCC: case 0xCD: case 0xCE: case 0xCF: return 'i';
    case 0xD1: case 0x143: return 'n';
    case 0xD2: case 0xD3: case 0xD4: case 0xD5: case 0xD6: case 0xD8: case 0x14C: return 'o';
    case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0x16A: return 'u';
    case 0xDD: case 0x178: return 'y';
    case 0xDF: return 's';
    case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xE4: case 0xE5: case 0x101: case 0x103: case 0x105: return 'a';
    case 0xE7: case 0x107: case 0x10D: return 'c';
    case 0xE8: case 0xE9: case 0xEA: case 0xEB: case 0x113: case 0x11B: return 'e';
    case 0xEC: case 0xED: case 0xEE: case 0xEF: return 'i';
    case 0xF1: case 0x144: return 'n';
    case 0xF2: case 0xF3: case 0xF4: case 0xF5: case 0xF6: case 0xF8: case 0x14D: return 'o';
    case 0xF9: case 0xFA: case 0xFB: case 0xFC: case 0x16B: return 'u';
    case 0xFD: case 0xFF: return 'y';
    case 0x2018: case 0x2019: return '\'';
    case 0x201C: case 0x201D: return '"';
    case 0x2013: case 0x2014: return '-';
    default: return 0;
    }
}

// The printable characters of the US QWERTY layout, the game's default keyboard table (0x00be91f0): a key and
// whether Shift is needed for it.
CharKey key_for_char(char c)
{
    static const struct { char plain, shifted; uint8_t dik; } kMap[] = {
        {'1', '!', 0x02}, {'2', '@', 0x03}, {'3', '#', 0x04}, {'4', '$', 0x05}, {'5', '%', 0x06},
        {'6', '^', 0x07}, {'7', '&', 0x08}, {'8', '*', 0x09}, {'9', '(', 0x0A}, {'0', ')', 0x0B},
        {'-', '_', 0x0C}, {'=', '+', 0x0D},
        {'q', 'Q', 0x10}, {'w', 'W', 0x11}, {'e', 'E', 0x12}, {'r', 'R', 0x13}, {'t', 'T', 0x14},
        {'y', 'Y', 0x15}, {'u', 'U', 0x16}, {'i', 'I', 0x17}, {'o', 'O', 0x18}, {'p', 'P', 0x19},
        {'[', '{', 0x1A}, {']', '}', 0x1B},
        {'a', 'A', 0x1E}, {'s', 'S', 0x1F}, {'d', 'D', 0x20}, {'f', 'F', 0x21}, {'g', 'G', 0x22},
        {'h', 'H', 0x23}, {'j', 'J', 0x24}, {'k', 'K', 0x25}, {'l', 'L', 0x26}, {';', ':', 0x27},
        {'\'', '"', 0x28}, {'`', '~', 0x29}, {'\\', '|', 0x2B},
        {'z', 'Z', 0x2C}, {'x', 'X', 0x2D}, {'c', 'C', 0x2E}, {'v', 'V', 0x2F}, {'b', 'B', 0x30},
        {'n', 'N', 0x31}, {'m', 'M', 0x32}, {',', '<', 0x33}, {'.', '>', 0x34}, {'/', '?', 0x35},
        {' ', ' ', 0x39},
    };
    for (const auto& r : kMap)
    {
        if (c == r.plain) return {r.dik, false};
        if (c == r.shifted) return {r.dik, true};
    }
    return {0, false};
}

void text_queue(uint32_t menu, const std::string& text)
{
    const uint32_t field = menu + 0x34;                  // TextEditMenu::m_editor
    if (!M8(field + 0x21))                               // not editing: the keys would reach the menu instead
    {
        fnv_host_log("[kbd] the text field is not active, dropping the text\n");
        g_text_busy = false;
        return;
    }
    uint32_t len = M16(field + 4);
    const uint32_t data = M32(field);
    if (len == 0xffff && data) len = (uint32_t)strlen(gstr(data));
    if (len > 64) len = 64;                              // a torn read must not queue thousands of keys
    auto add = [](uint8_t dik, bool down) { g_text_steps.push_back({dik, down}); };
    add(0xC7, true); add(0xC7, false);                   // Home
    for (uint32_t i = 0; i < len; ++i) { add(0xD3, true); add(0xD3, false); }   // Delete the old text
    bool shift = false;
    std::string skipped;
    for (size_t i = 0; i < text.size();)
    {
        const uint32_t cp = utf8_next(text, i);
        const char ch = cp < 0x80 ? (char)cp : fold_latin(cp);
        const CharKey k = ch ? key_for_char(ch) : CharKey{0, false};
        if (!k.dik) { if (skipped.size() < 16) skipped += '?'; continue; }
        if (k.shift != shift) { add(0x2A, k.shift); shift = k.shift; }   // Shift around the key it modifies
        add(k.dik, true); add(k.dik, false);
    }
    if (shift) add(0x2A, false);
    g_text_busy = true;
    char m[192];
    snprintf(m, sizeof m, "[kbd] typing \"%.80s\" into the text field (%u old characters)%s%s\n", text.c_str(), len,
             skipped.empty() ? "" : ", cannot type: ", skipped.c_str());
    fnv_host_log(m);
}

// one key event per poll, from the keyboard's GetDeviceState (the main thread)
void text_poll()
{
    const uint32_t menu = M32(0x01077404u);              // TextEditMenu* while the game asks for text
    if (!menu)
    {
        bool busy = !g_text_steps.empty();
        for (int i = 0; i < 256; ++i)
            if (g_text_held[i]) { pal_input_key(i, false); g_text_held[i] = false; busy = true; }
        g_text_steps.clear();
        {
            std::lock_guard<std::mutex> lk(g_text_mx);
            if (g_text_ready) { g_text_ready = false; busy = true; }
        }
        if (busy)
        {
            g_text_busy = false;
            fnv_host_log("[kbd] text delivery stopped: the dialog closed\n");
        }
        return;
    }
    if (g_text_steps.empty())
    {
        std::string text;
        {
            std::lock_guard<std::mutex> lk(g_text_mx);
            if (!g_text_ready) return;
            text = g_text_result;
            g_text_ready = false;
        }
        text_queue(menu, text);
        if (g_text_steps.empty()) return;                // the field was not active (text_queue said so)
    }
    const TextStep st = g_text_steps.front();
    g_text_steps.pop_front();
    g_text_held[st.dik] = st.down;
    pal_input_key(st.dik, st.down);
    if (g_text_steps.empty())
    {
        bool held = false;
        for (int i = 0; i < 256; ++i) held = held || g_text_held[i];
        if (!held) g_text_busy = false;
    }
}
} // namespace

std::mutex g_queue_mx;
std::deque<std::string> g_queue;     // console lines from the host (pal_console_line), run at the next poll

PalBoot g_pal_boot;
void pal_boot_stage(uint32_t stage)
{
    if (stage > g_pal_boot.stage) g_pal_boot.stage = stage;
}

// FO3 port: the quick start's lines are FNV's opening (Doc Mitchell's house, FalloutNV.esm form IDs); FO3 needs its
// own (Vault 101). Off until then.
void pal_start_quick() { fnv_host_log("[start] FNV_START=quick is not available in the FO3 port yet\n"); }
void pal_console_line(const char* line)
{
    std::lock_guard<std::mutex> lk(g_queue_mx);
    g_queue.push_back(line);
}

// the software keyboard's text (host_window_switch.cpp), delivered by pal_start_tick
void pal_text_input(const char* utf8)
{
    std::lock_guard<std::mutex> lk(g_text_mx);
    g_text_result = utf8 ? utf8 : "";
    g_text_ready = true;
    g_text_busy = true;                 // cleared by text_poll once the dialog has the text
}
bool pal_text_busy() { return g_text_busy; }

// called from the keyboard's GetDeviceState: the main thread, once per input poll
void pal_start_tick(FnvCpu& s)
{
    text_poll();
    for (;;)
    {
        std::string line;
        {
            std::lock_guard<std::mutex> lk(g_queue_mx);
            if (g_queue.empty()) break;
            line = g_queue.front();
            g_queue.pop_front();
        }
        uint32_t eax = s.eax, ecx = s.ecx, edx = s.edx;
        run_line(s, line.c_str());
        s.eax = eax; s.ecx = ecx; s.edx = edx;
    }
    uint32_t player = M32(kPlayer);
    uint32_t cell = player ? M32(player + kRefParentCell) : 0;
    // start-up progress: the main menu is up, then the player is in a cell
    if (M32(kStartMenu) && player && !cell) pal_boot_stage(kBootMenu);
    else if (cell && g_pal_boot.stage >= kBootMenu) pal_boot_stage(kBootWorld);
    if (g_state == kOff || g_state == kDone) return;
    if (g_state == kWaitMenu)
    {
        if (held(M32(kStartMenu) && player && !cell, 2500))
        {
            uint32_t eax = s.eax, ecx = s.ecx, edx = s.edx;
            run_line(s, kStartCell);
            s.eax = eax; s.ecx = ecx; s.edx = edx;
            g_state = kWaitWorld;
            g_timing = false;
        }
    }
    else if (g_state == kWaitWorld)
    {
        if (held(cell != 0, 3000))
        {
            uint32_t eax = s.eax, ecx = s.ecx, edx = s.edx;
            g_house_cell = cell;
            for (const char* line : kAfterDocsHouse) run_line(s, line);
            s.eax = eax; s.ecx = ecx; s.edx = edx;
            g_state = kWaitOutside;
            g_timing = false;
        }
    }
    else if (g_state == kWaitOutside)
    {
        if (held(cell && cell != g_house_cell, 1500))
        {
            uint32_t eax = s.eax, ecx = s.ecx, edx = s.edx;
            for (const char* line : kOnPorch) run_line(s, line);
            s.eax = eax; s.ecx = ecx; s.edx = edx;
            g_state = kDone;
            pal_boot_stage(kBootPorch);
        }
    }
}
