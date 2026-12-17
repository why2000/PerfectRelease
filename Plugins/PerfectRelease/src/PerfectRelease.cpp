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
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

using namespace PluginSDK;
using PerfectRelease::HookState;
using PerfectRelease::NowMs;
using PerfectRelease::TimingWatch;

namespace {

// A press whose skill shows no Perfect Timing state this long after the press
// is not a Perfect Timing skill (another skill on the key, a click in a menu,
// not enough mana): the plugin leaves that press alone.
constexpr double kNoSkillMs = 400.0;
// One-button mode: a key-up that came before the skill was confirmed is held
// back at most this long after the press. The game creates the skill's state
// 10 to 35 ms after the press, so a click that uses a currency item or a menu
// is only delayed by this.
constexpr double kConfirmMs = 100.0;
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
        if (st.pressSeq != m_lastPressSeq) {
            m_lastPressSeq = st.pressSeq;
            m_done = false;
            m_helper = 0;
            m_sawSkill = false;
            m_signalMs = 0.0;
            m_goneSinceMs = 0.0;
        }
        const bool charging =
            st.state == HookState::Held || st.state == HookState::Latched || st.state == HookState::Pending;
        Snapshot snap;
        if (charging && inGame) snap = ctx()->Game.GetSnapshot(EntityType::Player);
        const uint64_t actor = snap.Player.Components.Actor, entity = snap.Player.Address;
        m_timing.SetCharge(charging && inGame, actor, entity);
        if (!charging || m_done) return;

        const double elapsed = now - st.pressMs;
        const auto s = m_timing.ReadNow(actor, entity);
        // This use's helper is the one seen in state 0 (charging). A helper
        // already past 0 at the press belongs to the previous use, which is
        // still ending.
        if (!m_helper && s.valid && s.state == 0) m_helper = s.helper;
        if (m_helper) m_hook.Confirm(m_lastPressSeq);   // one-button mode may keep this press down
        // A Perfect Timing state seen since the press, also the previous use's:
        // the new use may be queued behind the previous one's end animation,
        // so wait the full kNoSkillMs for it instead of the short confirm wait.
        if (s.valid) m_sawSkill = true;
        if (st.state == HookState::Pending && !m_helper && !m_sawSkill && elapsed > kConfirmMs) {
            m_hook.Abort();   // not a Perfect Timing skill: the held key-up goes out now
            m_done = true;
            return;
        }
        const bool mine = m_helper && s.valid && s.helper == m_helper;
        if (m_helper && !mine) {
            if (m_goneSinceMs == 0.0) m_goneSinceMs = now;
        } else {
            m_goneSinceMs = 0.0;
        }
        const bool noSkill = !m_helper && elapsed > kNoSkillMs;
        const bool gone = m_goneSinceMs != 0.0 && now - m_goneSinceMs > kGoneMs;
        if (!gameInFront || blocked || !inGame || noSkill || gone || elapsed > kMaxChargeMs) {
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
            m_done = true;
        }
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

    Settings m_settings;
    PerfectRelease::InputHook m_hook;
    TimingWatch m_timing;
    DWORD m_timingPid = 0;
    uint64_t m_lastPressSeq = 0;
    bool m_done = false;          // this charge is settled (released or left to the player)
    uint64_t m_helper = 0;        // this use's Perfect Timing helper
    bool m_sawSkill = false;      // any Perfect Timing state seen since the press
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
    "1.1.2",
    "why",
    "Releases channelled skills as soon as the Perfect Timing window opens. The timing is read from the game, so slows and speed buffs do not throw it off.")
