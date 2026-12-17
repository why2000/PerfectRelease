// PerfectRelease: lets go of a channelled skill at the Perfect Timing moment.
//
// InputHook.h watches the bound key (low-level hook) and sends the key-up.
// TimingWatch.h reads the game's own Perfect Timing state of the skill in use.
// This file wires them to the host: settings, the per-frame decision in
// DrawUI, and the settings tab.
#ifndef PLUGIN_EXPORTS
#define PLUGIN_EXPORTS
#endif
#include "../../../POEFixer/plugin_sdk/PluginSDK.h"
#include "lang_en.generated.h"
#include "../../../POEFixer/imgui/imgui.h"
#include "../../../POEFixer/imgui/IconsFontAwesome6.h"
#include "../../../POEFixer/plugin_sdk/PluginUi.h"

#include "InputHook.h"
#include "TimingWatch.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <random>
#include <set>
#include <string>
#include <vector>

using namespace PluginSDK;
using PerfectRelease::HookState;
using PerfectRelease::NowMs;
using PerfectRelease::TimingWatch;

namespace {

// A press whose skill shows no Perfect Timing state this long after the press
// is not a Perfect Timing skill (another skill on the key, a click in a menu,
// not enough mana): the plugin leaves that press alone.
constexpr double kNoSkillMs = 400.0;
// One-button mode keeps the key down only for presses that start a Perfect
// Timing skill. The game creates the skill's state about one server round trip
// after the press (30 to 120 ms), and before that a skill press and any other
// click look the same. So a click on an inventory or stash grid (using a
// currency item) is never held, and any other press waits for the skill's
// state up to kNoSkillMs.
// The skill's state disappeared for this long: the game ended the use (it
// released by itself, was cancelled or interrupted).
constexpr double kGoneMs = 100.0;
// Safety net: never hold a key longer than this.
constexpr double kMaxChargeMs = 10000.0;

struct Settings {
    bool autoRelease = true;
    bool oneButton = false;
    int skillKey = 0;     // virtual key; 0 = none chosen yet
    int extraDelayMs = 0; // wait this long after the window opens
    bool randomDelay = false; // and a random 10 to 50 ms more, new for every release

    void Save(const std::filesystem::path& dir) const {
        std::error_code ec;
        std::filesystem::create_directories(dir / "config", ec);
        std::ofstream f(dir / "config" / "settings.txt");
        if (!f.is_open()) return;
        f << "AutoRelease=" << (autoRelease ? 1 : 0) << "\n"
          << "OneButton=" << (oneButton ? 1 : 0) << "\n"
          << "SkillKey=" << skillKey << "\n"
          << "OffsetMs=" << extraDelayMs << "\n"
          << "RandomDelay=" << (randomDelay ? 1 : 0) << "\n";
    }

    void Load(const std::filesystem::path& dir) {
        std::ifstream f(dir / "config" / "settings.txt");
        std::string line;
        auto toInt = [](const std::string& v, int lo, int hi, int def) {
            try { return std::clamp(std::stoi(v), lo, hi); } catch (...) { return def; }
        };
        while (std::getline(f, line)) {
            const auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
            if (k == "AutoRelease") autoRelease = v == "1";
            else if (k == "OneButton") oneButton = v == "1";
            else if (k == "SkillKey") skillKey = toInt(v, 0, 0xFE, 0);
            else if (k == "OffsetMs") extraDelayMs = toInt(v, 0, kMaxExtraDelayMs, 0);
            else if (k == "RandomDelay") randomDelay = v == "1";
        }
    }

    static constexpr int kMaxExtraDelayMs = 200;
    static constexpr int kRandomMinMs = 10, kRandomMaxMs = 50;
};

}  // namespace

class PerfectReleasePlugin : public Plugin {
public:
    const char* GetName() const override { return "PerfectRelease"; }

    void OnEnable(bool) override {
        BindImGui();
        if (!HostCompatible()) {
            ctx()->Log.Error("PerfectRelease: host ABI mismatch, plugin inactive");
            return;
        }
        m_settings.Load(DirectoryPath());
        RestartHook();
        ctx()->Log.Info("PerfectRelease: enabled");
    }

    void OnDisable() override {
        m_hook.Stop();
        m_timing.Stop();
        m_timingPid = 0;
        if (HostCompatible()) m_settings.Save(DirectoryPath());
    }

    void SaveSettings() override {
        if (HostCompatible()) m_settings.Save(DirectoryPath());
    }

    void DrawUI() override {
        if (!HostCompatible()) return;
        BindImGui();
        Tick();
    }

    void DrawSettings() override {
        BindImGui();
        if (!HostCompatible()) return;
        using namespace PluginUi;
        bool changed = false;

        BeginCard("##release");
        Heading(ICON_FA_BOLT, I18n::Tr("card_release"), I18n::Tr("card_release_help"));
        DrawStatus();
        changed |= Check(I18n::Tr("settings_auto_release"), "autoRelease", &m_settings.autoRelease,
                         I18n::Tr("settings_auto_release_tip"));
        changed |= Check(I18n::Tr("settings_one_button"), "oneButton", &m_settings.oneButton,
                         I18n::Tr("settings_one_button_tip"));

        const LabelColumn col({ I18n::Tr("settings_skill_key"), I18n::Tr("settings_extra_delay") });
        col.Row(I18n::Tr("settings_skill_key"));
        if (HotkeyCapture("##skillKey", &m_settings.skillKey, I18n::Tr("settings_skill_key_tip"))) {
            changed = true;
            RestartHook();
        }
        changed |= SliderIntRow(col, I18n::Tr("settings_extra_delay"), "##extraDelay", &m_settings.extraDelayMs, 0,
                                Settings::kMaxExtraDelayMs, "%d", I18n::Tr("settings_extra_delay_tip"));
        changed |= Check(I18n::Tr("settings_random_delay"), "randomDelay", &m_settings.randomDelay,
                         I18n::Tr("settings_random_delay_tip"));
        if (m_lastReleaseMs > 0.0) {
            Hint(I18n::TrF("last_release", { { "ms", std::to_string(static_cast<int>(m_lastReleaseMs)) } }).c_str());
        }
        EndCard();
        if (changed) m_settings.Save(DirectoryPath());
    }

private:
    void BindImGui() const {
        if (ctx() && ctx()->ImGuiContext)
            ImGui::SetCurrentContext(static_cast<ImGuiContext*>(ctx()->ImGuiContext));
    }

    void RestartHook() {
        m_hook.Stop();
        if (m_settings.skillKey > 0) {
            m_hook.Start(m_settings.skillKey);
            if (!m_hook.Running()) ctx()->Log.Error("PerfectRelease: could not install the input hook");
        }
    }

    // The state reader follows the game process (a restarted game is a new one).
    void TickTiming(bool inGame) {
        if (!inGame) return;
        const DWORD pid = ctx()->Game.GetProcessId();
        if (!pid || pid == m_timingPid) return;
        const uintptr_t base = ctx()->Memory.GetBaseAddress();
        if (!base) return;
        m_timing.Start(pid, base);
        m_timingPid = pid;
    }

    // ---- The per-frame decision: runs from DrawUI on the host's render thread.
    void Tick() {
        const double now = NowMs();
        const bool inGame = ctx()->Game.IsInGame();
        const bool gameInFront = ctx()->Game.IsForeground();   // the game or a POEFixer window
        const bool blocked = ctx()->Game.IsHostAutomationActive() || PluginUi::IsCapturingHotkey();
        TickTiming(inGame);

        m_hook.gameWindow = ctx()->Game.GetGameWindow();
        m_hook.oneButton = m_settings.oneButton;
        m_hook.armed = m_settings.autoRelease && inGame && !blocked && m_timing.GetStatus() >= TimingWatch::Status::Ready;

        const auto st = m_hook.Status();
#ifdef PR_DEBUG_LOG
        for (const auto& [at, what] : m_hook.DrainEvents()) Dbg(at, st.pressMs, what);
#endif
        if (st.pressSeq != m_lastPressSeq) {
#ifdef PR_DEBUG_LOG
            Dbg(now, st.pressMs, "---- press " + std::to_string(st.pressSeq) + (m_settings.oneButton ? " (one-button)" : ""));
            {
                POINT pt{};
                GetCursorPos(&pt);
                const HWND gw = ctx()->Game.GetGameWindow();
                POINT cp = pt;
                if (gw) ScreenToClient(gw, &cp);
                RECT cr{};
                if (gw) GetClientRect(gw, &cr);
                char line[200];
                std::snprintf(line, sizeof(line), "cursor screen=%ld,%ld client=%ld,%ld client size=%ldx%ld", pt.x, pt.y, cp.x,
                              cp.y, cr.right, cr.bottom);
                Dbg(now, st.pressMs, line);
                {
                    const auto gs = ctx()->Game.GetSnapshot(EntityType::Player);
                    std::snprintf(line, sizeof(line), "skill tree visible=%d paused=%d", gs.IsSkillTreeVisible ? 1 : 0,
                                  gs.IsPaused ? 1 : 0);
                    Dbg(now, st.pressMs, line);
                }
                DumpUiUnderCursor(now, st.pressMs, cp);
                DumpAllVisible(now, st.pressMs, cp);
                m_probePress = st.pressSeq;
                m_probeTaken = false;
                for (const auto& inv : ctx()->Inventory.GetAll()) {
                    if (!inv.Grid.Valid) continue;
                    const float w = inv.TotalBoxesX * inv.Grid.CellSize, h = inv.TotalBoxesY * inv.Grid.CellSize;
                    const bool in = cp.x >= inv.Grid.GridScreenX && cp.x < inv.Grid.GridScreenX + w &&
                                    cp.y >= inv.Grid.GridScreenY && cp.y < inv.Grid.GridScreenY + h;
                    std::snprintf(line, sizeof(line), "  inventory %d grid valid %dx%d at %.0f,%.0f cell %.1f -> %.0fx%.0f%s",
                                  inv.InventoryId, inv.TotalBoxesX, inv.TotalBoxesY, inv.Grid.GridScreenX,
                                  inv.Grid.GridScreenY, inv.Grid.CellSize, w, h, in ? "  CURSOR INSIDE" : "");
                    Dbg(now, st.pressMs, line);
                }
            }
#endif
            m_lastPressSeq = st.pressSeq;
            m_done = false;
            m_helper = 0;
            m_signalMs = 0.0;
            m_goneSinceMs = 0.0;
            m_onGrid = false;
            m_pressUi.clear();
            if (inGame) {
                bool side = false, chat = false;
                m_pressUi = UiUnderCursor(&side, &chat);   // also without one-button mode, to learn the open ground
                m_onGrid = m_settings.oneButton && (side || chat || CursorOnItemGrid() || OnPanel(m_pressUi));
#ifdef PR_DEBUG_LOG
                if (chat) Dbg(now, st.pressMs, "cursor on the chat window with the typing box open");
#endif
                // A press left alone only because of an unknown full-screen
                // element: if it still starts the skill, that element is open
                // ground (learned below, so the next press there works).
                m_learnFromPress = m_onGrid && !side && !chat && !m_pressUi.empty();
#ifdef PR_DEBUG_LOG
                if (side) Dbg(now, st.pressMs, "cursor on a side panel");
#endif
            }
#ifdef PR_DEBUG_LOG
            if (m_onGrid) Dbg(now, st.pressMs, "cursor on a panel or item grid: leave this press alone");
            {
                std::string u;
                for (const auto& e : m_pressUi) u += e + (m_openGround.count(e) ? " " : "* ");
                Dbg(now, st.pressMs, "under cursor (* = not open ground): " + u + "| open ground known: " + std::to_string(m_openGround.size()));
            }
#endif
        }
        const bool charging =
            st.state == HookState::Held || st.state == HookState::Latched || st.state == HookState::Pending;
        Snapshot snap;
        if (charging && inGame) snap = ctx()->Game.GetSnapshot(EntityType::Player);
        const uint64_t actor = snap.Player.Components.Actor, entity = snap.Player.Address;
        m_timing.SetCharge(charging && inGame, actor, entity);
#ifdef PR_DEBUG_LOG
        if (m_probePress == st.pressSeq && inGame) ProbeEarly(now, st.pressMs, actor, entity, snap.Player.Components.Actor ? snap : ctx()->Game.GetSnapshot(EntityType::Player));
#endif
        if (m_learnFromPress) {
            if (now - st.pressMs > kNoSkillMs || !inGame) {
                m_learnFromPress = false;
            } else {
                const auto ls = snap.Player.Address ? snap : ctx()->Game.GetSnapshot(EntityType::Player);
                const auto r = m_timing.ReadNow(ls.Player.Components.Actor, ls.Player.Address);
                if (r.valid && r.state == 0) {
                    m_openGround.insert(m_pressUi.begin(), m_pressUi.end());
                    m_learnFromPress = false;
#ifdef PR_DEBUG_LOG
                    Dbg(now, st.pressMs, "a press left alone started the skill: learned its spot as open ground");
#endif
                }
            }
        }
        if (!charging || m_done) return;
        if (m_onGrid) {
            m_hook.Abort();   // an item click: a held-back key-up goes out now, a held key is left to the player
            m_done = true;
            return;
        }
        const double elapsed = now - st.pressMs;
        const auto s = m_timing.ReadNow(actor, entity);
        // This use's helper is the one seen in state 0 (charging). A helper
        // already past 0 at the press belongs to the previous use, which is
        // still ending.
        if (!m_helper && s.valid && s.state == 0) {
            m_helper = s.helper;
            // This press started the skill: what was under the cursor is open
            // ground (learned per session, so a patch that reorders the UI
            // needs no update).
            m_openGround.insert(m_pressUi.begin(), m_pressUi.end());
        }
        if (m_helper) m_hook.Confirm(m_lastPressSeq);   // one-button mode may keep this press down
#ifdef PR_DEBUG_LOG
        {
            static const char* names[] = { "Idle", "Observing", "Held", "Latched", "Released", "Passive", "Pending" };
            const auto act = actor ? ctx()->Components.ReadActorAction(actor) : ActorAction{};
            const auto anim = actor ? ctx()->Components.ReadActor(actor) : Actor{};
            char line[320];
            std::snprintf(line, sizeof(line),
                          "frame hook=%s read=%s state=%d helper=%llX mine=%llX learned=%d action=0x%X anim=%s(%d)",
                          names[static_cast<int>(st.state)], s.valid ? "ok" : "none", s.state,
                          static_cast<unsigned long long>(s.helper), static_cast<unsigned long long>(m_helper),
                          m_timing.Learned() ? 1 : 0, act.Flags, anim.AnimationName.c_str(),
                          anim.AnimationId);
            if (line != m_dbgLast) { Dbg(now, st.pressMs, line); m_dbgLast = line; }
        }
#endif
        const bool mine = m_helper && s.valid && s.helper == m_helper;
        if (m_helper && !mine) {
            if (m_goneSinceMs == 0.0) m_goneSinceMs = now;
        } else {
            m_goneSinceMs = 0.0;
        }
        const bool noSkill = !m_helper && elapsed > kNoSkillMs;
        const bool gone = m_goneSinceMs != 0.0 && now - m_goneSinceMs > kGoneMs;
        if (!gameInFront || blocked || !inGame || noSkill || gone || elapsed > kMaxChargeMs) {
#ifdef PR_DEBUG_LOG
            Dbg(now, st.pressMs, std::string("ABORT:") + (!gameInFront ? " not-in-front" : "") + (blocked ? " blocked" : "") +
                                     (!inGame ? " not-in-game" : "") + (noSkill ? " no-skill" : "") + (gone ? " gone" : "") +
                                     (elapsed > kMaxChargeMs ? " max-time" : ""));
#endif
            m_hook.Abort();   // a latched key is let go, a held one is left to the player
            m_done = true;
            return;
        }
        // State 1: the window opened. 2 follows about 65 ms later (the flash).
        if (m_signalMs == 0.0 && mine && (s.state == 1 || s.state == 2)) {
            m_signalMs = now;
            m_waitMs = m_settings.extraDelayMs;
            if (m_settings.randomDelay) {
                std::uniform_int_distribution<int> extra(Settings::kRandomMinMs, Settings::kRandomMaxMs);
                m_waitMs += extra(m_rng);
            }
        }
        if (m_signalMs != 0.0 && now - m_signalMs >= m_waitMs) {
            if (m_hook.Release()) m_lastReleaseMs = now - st.pressMs;
#ifdef PR_DEBUG_LOG
            Dbg(now, st.pressMs, "RELEASE (window state " + std::to_string(s.state) + ")");
#endif
            m_done = true;
        }
    }

    // The cursor is over an open inventory or stash grid (the game reports each
    // open grid's screen position). Grids with implausible cells (the belt
    // display, a placeholder at 0,0) are skipped.
    bool CursorOnItemGrid() const {
        const HWND gw = ctx()->Game.GetGameWindow();
        if (!gw) return false;
        POINT p{};
        if (!GetCursorPos(&p) || !ScreenToClient(gw, &p)) return false;
        RECT cr{};
        if (!GetClientRect(gw, &cr)) return false;
        for (const auto& inv : ctx()->Inventory.GetAll()) {
            const auto& g = inv.Grid;
            if (!g.Valid || g.CellSize < 20.0f || g.CellSize > 250.0f) continue;
            if (inv.TotalBoxesX <= 0 || inv.TotalBoxesY <= 0 || inv.TotalBoxesX > 256 || inv.TotalBoxesY > 256) continue;
            const float x0 = (std::max)(g.GridScreenX, 0.0f), y0 = (std::max)(g.GridScreenY, 0.0f);
            const float x1 = (std::min)(g.GridScreenX + inv.TotalBoxesX * g.CellSize, static_cast<float>(cr.right));
            const float y1 = (std::min)(g.GridScreenY + inv.TotalBoxesY * g.CellSize, static_cast<float>(cr.bottom));
            if (p.x >= x0 && p.x < x1 && p.y >= y0 && p.y < y1) return true;
        }
        return false;
    }

    // The game's full-screen top-level UI elements under the cursor ("23"):
    // visible, with a screen rect that holds the cursor. Panels (inventory, social, vendor,
    // passive tree, world map) are top-level elements of their own; the world
    // view, its labels and the HUD sit inside the few that cover the screen.
    //
    // Side panels (inventory, friends, skills, vendor, stash) are recognised by
    // their shape, without learning: full height, a quarter to half of the
    // screen wide, against the left or right edge. Nothing in the world view
    // has that shape. *sidePanel is set when the cursor is on one.
    //
    // The chat window (on the left, about a third of the screen wide,
    // not full height) shows only its message area until the typing box is
    // opened; then its tab strip, channel selector and input bar are visible
    // too. *chatTyping is set when the cursor is on the chat window while the
    // typing box is open (player names can be right-clicked then).
    //
    // Elements are named by their address: their position in the game's list
    // changes, for example when the typing box opens.
    std::vector<std::string> UiUnderCursor(bool* sidePanel, bool* chatTyping) const {
        std::vector<std::string> out;
        *sidePanel = false;
        *chatTyping = false;
        const HWND gw = ctx()->Game.GetGameWindow();
        const uintptr_t root = ctx()->Ui.GetGameUiRoot();
        if (!gw || !root) return out;
        POINT p{};
        if (!GetCursorPos(&p) || !ScreenToClient(gw, &p)) return out;
        RECT cr{};
        if (!GetClientRect(gw, &cr) || cr.right <= 0 || cr.bottom <= 0) return out;
        const float W = static_cast<float>(cr.right), H = static_cast<float>(cr.bottom);
        const auto top = ctx()->Ui.GetChildren(root);
        for (int i = 0; i < static_cast<int>(top.size()) && i < 400; ++i) {
            float x, y, w, h;
            if (!ctx()->Ui.IsVisible(top[i]) || !ctx()->Ui.ComputeScreenRect(top[i], x, y, w, h)) continue;
            if (!(p.x >= x && p.x < x + w && p.y >= y && p.y < y + h)) continue;
            // On the left, or just right of an open left side panel.
            const bool chatShape = x <= W * 0.4f && w >= W * 0.2f && w <= W * 0.5f && h >= H * 0.2f && h <= H * 0.6f &&
                                   y >= H * 0.1f && y + h <= H * 0.95f;
            if (chatShape) {
                int shown = 0;
                for (uintptr_t k : ctx()->Ui.GetChildren(top[i]))
                    if (ctx()->Ui.IsVisible(k)) ++shown;
                if (shown >= 3) *chatTyping = true;
            }
            // Only full-screen elements are compared with the open ground (the
            // world map and the atlas are full-screen; the chat box and small
            // pop-ups are not, and must not count as panels).
            if (w >= W * 0.95f && h >= H * 0.95f) {
                char a[24];
                std::snprintf(a, sizeof(a), "%llX", static_cast<unsigned long long>(top[i]));
                out.push_back(a);
            }
            const bool fullHeight = y <= H * 0.02f && h >= H * 0.95f;
            const bool sideWidth = w >= W * 0.2f && w <= W * 0.5f;
            const bool atEdge = x <= W * 0.01f || x + w >= W * 0.99f;
            if (fullHeight && sideWidth && atEdge) *sidePanel = true;
        }
        return out;
    }

    // Other panels: the passive tree is open, or an element is under the cursor
    // that was never under it on a press that started the skill (the world map,
    // the atlas, a vendor's shop window). Until the first skill press of the
    // session these are not known; side panels and item grids always are.
    bool OnPanel(const std::vector<std::string>& ui) const {
        if (ctx()->Game.GetSnapshot(EntityType::Player).IsSkillTreeVisible) return true;
        if (m_openGround.empty()) return false;
        for (const auto& e : ui)
            if (!m_openGround.count(e)) return true;
        return false;
    }

    void DrawStatus() {
        using namespace PluginUi;
        const auto pal = Colors();
        const ImU32 ok = ImGui::GetColorU32(pal.Success), warn = ImGui::GetColorU32(pal.Warning),
                    err = ImGui::GetColorU32(pal.Error), off = ImGui::GetColorU32(pal.TextDisabled);
        const auto ts = m_timing.GetStatus();
        if (m_settings.skillKey <= 0) {
            StatusPill(I18n::Tr("status_no_key"), warn);
        } else if (!m_hook.Running()) {
            StatusPill(I18n::Tr("status_no_hook"), err);
        } else if (!m_settings.autoRelease) {
            StatusPill(I18n::Tr("status_off"), off);
        } else if (ts == TimingWatch::Status::NoAccess) {
            StatusPill(I18n::Tr("status_no_access"), err);
        } else if (ts == TimingWatch::Status::Unsupported) {
            StatusPill(I18n::Tr("status_unsupported"), err);
            Hint(I18n::Tr("status_unsupported_hint"));
        } else if (ts == TimingWatch::Status::Stopped || ts == TimingWatch::Status::Starting ||
                   !ctx()->Game.IsInGame()) {
            StatusPill(I18n::Tr("status_waiting"), off);
        } else {
            const auto s = m_hook.Status().state;
            const bool charging = s == HookState::Held || s == HookState::Latched || s == HookState::Pending;
            StatusPill(charging ? I18n::Tr("status_charging") : I18n::Tr("status_ready"), ok);
        }
    }

#ifdef PR_DEBUG_LOG
    void Dbg(double at, double pressMs, const std::string& what) {
        if (!m_dbg.is_open()) {
            m_dbg.open(DirectoryPath() / "onebutton_debug.txt", std::ios::app);
            m_dbg << "==== session\n";
        }
        char t[32];
        std::snprintf(t, sizeof(t), "%8.1f ", at - pressMs);
        m_dbg << t << what << "\n";
        m_dbg.flush();
    }
    // Visible UI elements whose screen rect holds the cursor, depth-first from
    // the game UI root (depth 6, at most 400 lines).
    void DumpUiUnderCursor(double now, double pressMs, POINT cp) {
        const uintptr_t root = ctx()->Ui.GetGameUiRoot();
        if (!root) { Dbg(now, pressMs, "ui: no game ui root"); return; }
        int lines = 0;
        std::vector<int> path;
        std::function<void(uintptr_t, int)> walk = [&](uintptr_t e, int depth) {
            if (lines >= 400 || depth > 6) return;
            const auto kids = ctx()->Ui.GetChildren(e);
            for (int i = 0; i < static_cast<int>(kids.size()) && i < 200; ++i) {
                const uintptr_t c = kids[i];
                if (!ctx()->Ui.IsVisible(c)) continue;
                float x, y, w, h;
                if (!ctx()->Ui.ComputeScreenRect(c, x, y, w, h)) continue;
                const bool in = cp.x >= x && cp.x < x + w && cp.y >= y && cp.y < y + h;
                path.push_back(i);
                if (in) {
                    std::string p;
                    for (int k : path) p += std::to_string(k) + ".";
                    const auto el = ctx()->Ui.Read(c);
                    char line[300];
                    std::snprintf(line, sizeof(line), "  ui %-24s depth %d rect %.0f,%.0f %.0fx%.0f kids %d id=%s", p.c_str(),
                                  depth, x, y, w, h, el.ChildCount, ctx()->Ui.GetStringId(c).c_str());
                    Dbg(now, pressMs, line);
                    ++lines;
                    walk(c, depth + 1);
                }
                path.pop_back();
            }
        };
        walk(root, 1);
        Dbg(now, pressMs, "  ui: " + std::to_string(lines) + " visible elements under the cursor");
    }
    // Early-sign search: the player's entity, its Actor component and the
    // objects they point to, snapshotted at the press; every qword that
    // changes in the first 150 ms is logged (offsets relative to its block).
    struct ProbeBlock { std::string name; uint64_t addr; std::vector<uint64_t> words; };
    std::vector<ProbeBlock> m_probe;
    uint64_t m_probePress = 0;
    bool m_probeTaken = false;
    void ProbeEarly(double now, double pressMs, uint64_t actor, uint64_t entity, const Snapshot& snap) {
        const double t = now - pressMs;
        auto readBlock = [&](uint64_t addr, size_t bytes, std::vector<uint64_t>& out) {
            out.assign(bytes / 8, 0);
            return ctx()->Memory.Read(addr, out.data(), bytes);
        };
        auto plausible = [](uint64_t p) { return p >= 0x10000 && p < 0x7FFFFFFF0000ull && (p & 7) == 0; };
        if (!m_probeTaken) {
            m_probeTaken = true;
            m_probe.clear();
            std::vector<std::pair<std::string, uint64_t>> roots;
            if (entity) roots.push_back({ "entity", entity });
            if (actor) roots.push_back({ "actor", actor });
            const auto& c = snap.Player.Components;
            if (c.Buffs) roots.push_back({ "buffs", c.Buffs });
            if (c.Stats) roots.push_back({ "stats", c.Stats });
            if (actor) {
                for (const auto& sk : ctx()->Components.EnumerateActiveSkills(actor)) {
                    if (!sk.IsOnSkillBar || !sk.SkillDetailsAddr) continue;
                    roots.push_back({ "slot" + std::to_string(sk.SkillSlotIndex + 1) + ":" + sk.Name, sk.SkillDetailsAddr });
                }
            }
            for (const auto& [name, addr] : roots) {
                ProbeBlock b{ name, addr, {} };
                if (!readBlock(addr, 0x1000, b.words)) continue;
                const auto words = b.words;
                m_probe.push_back(std::move(b));
                if (name != "actor" && name != "entity" && name.rfind("slot", 0) != 0) continue;
                int n = 0;
                for (size_t i = 0; i < words.size() && n < 160; ++i) {
                    if (!plausible(words[i]) || words[i] == addr) continue;
                    ProbeBlock k{ name + "+" + std::to_string(i * 8) + "->", words[i], {} };
                    if (readBlock(words[i], 0x300, k.words)) { m_probe.push_back(std::move(k)); ++n; }
                }
            }
            Dbg(now, pressMs, "probe: " + std::to_string(m_probe.size()) + " blocks snapshotted");
            return;
        }
        if (t > 150.0) { m_probePress = 0; return; }
        if (actor) {
            std::string stages;
            for (const auto& sk : ctx()->Components.EnumerateActiveSkills(actor)) {
                if (!sk.IsOnSkillBar) continue;
                stages += " slot" + std::to_string(sk.SkillSlotIndex + 1) + "=" + std::to_string(sk.UseStage) + "/uses" +
                          std::to_string(sk.TotalUses) + (sk.CanBeUsed ? "" : "/cannot");
            }
            if (stages != m_dbgStages) { Dbg(now, pressMs, "  skill bar:" + stages); m_dbgStages = stages; }
        }
        for (auto& b : m_probe) {
            std::vector<uint64_t> cur;
            if (!readBlock(b.addr, b.words.size() * 8, cur)) continue;
            for (size_t i = 0; i < cur.size(); ++i) {
                if (cur[i] == b.words[i]) continue;
                char line[200];
                std::snprintf(line, sizeof(line), "  chg %s0x%zX: %llX -> %llX", b.name.c_str(), i * 8,
                              static_cast<unsigned long long>(b.words[i]), static_cast<unsigned long long>(cur[i]));
                Dbg(now, pressMs, line);
                b.words[i] = cur[i];
            }
        }
    }
    // Every visible UI element down to depth 4 (to find what appears only while
    // the chat typing box is open).
    void DumpAllVisible(double now, double pressMs, POINT cp) {
        const uintptr_t root = ctx()->Ui.GetGameUiRoot();
        if (!root) return;
        int lines = 0;
        std::vector<int> path;
        std::function<void(uintptr_t, int)> walk = [&](uintptr_t e, int depth) {
            if (lines >= 1500 || depth > 4) return;
            const auto kids = ctx()->Ui.GetChildren(e);
            for (int i = 0; i < static_cast<int>(kids.size()) && i < 300; ++i) {
                const uintptr_t c = kids[i];
                if (!ctx()->Ui.IsVisible(c)) continue;
                float x = 0, y = 0, w = 0, h = 0;
                ctx()->Ui.ComputeScreenRect(c, x, y, w, h);
                path.push_back(i);
                std::string p;
                for (int k : path) p += std::to_string(k) + ".";
                const auto el = ctx()->Ui.Read(c);
                std::string text = depth >= 2 ? ctx()->Ui.GetText(c) : std::string();
                if (text.size() > 40) text = text.substr(0, 40);
                for (auto& ch : text) if (ch == 10 || ch == 13) ch = 32;
                const bool in = cp.x >= x && cp.x < x + w && cp.y >= y && cp.y < y + h;
                char line[400];
                std::snprintf(line, sizeof(line), "  vis %-18s d%d rect %.0f,%.0f %.0fx%.0f type %u flags %08X kids %d%s text=%s",
                              p.c_str(), depth, x, y, w, h, static_cast<unsigned>(el.ElementType), el.Flags, el.ChildCount,
                              in ? " CURSOR" : "", text.c_str());
                Dbg(now, pressMs, line);
                ++lines;
                walk(c, depth + 1);
                path.pop_back();
            }
        };
        walk(root, 1);
    }
    std::ofstream m_dbg;
    std::string m_dbgLast, m_dbgStages;
#endif

    Settings m_settings;
    PerfectRelease::InputHook m_hook;
    TimingWatch m_timing;
    DWORD m_timingPid = 0;
    uint64_t m_lastPressSeq = 0;
    bool m_done = false;          // this charge is settled (released or left to the player)
    uint64_t m_helper = 0;        // this use's Perfect Timing helper
    bool m_onGrid = false;        // one-button mode: this press is a click on a panel or an item grid
    std::vector<std::string> m_pressUi;   // UI elements under the cursor at this press
    std::set<std::string> m_openGround;   // UI elements seen under the cursor on presses that started the skill
    bool m_learnFromPress = false;        // watch a press that was left alone for the skill starting anyway
    double m_signalMs = 0.0;      // when the window opened
    int m_waitMs = 0;             // how long to wait after that, this charge
    std::mt19937 m_rng{ std::random_device{}() };
    double m_goneSinceMs = 0.0;   // when the helper stopped being readable
    double m_lastReleaseMs = 0.0; // the last release, ms after the press
};

extern "C" PLUGIN_API Plugin* CreatePlugin() { return new PerfectReleasePlugin(); }
extern "C" PLUGIN_API void DestroyPlugin(Plugin* p) { delete p; }

POEFIXER_PLUGIN_INFO(
    "PerfectRelease",
    "Perfect Release",
    "1.1.3",
    "why",
    "Releases channelled skills as soon as the Perfect Timing window opens. The timing is read from the game, so slows and speed buffs do not throw it off.")
