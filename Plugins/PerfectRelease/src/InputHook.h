// InputHook: watches the bound skill key with low-level hooks and releases it
// for the player.
//
// The hook thread owns WH_KEYBOARD_LL (and WH_MOUSE_LL when the key is a mouse
// button). It decides, per physical event of the bound key, whether the game
// sees it. Release() injects the key-up the game needs; the physical events
// that follow (auto-repeat, the real key-up) are swallowed so the game does not
// start a second charge.
//
// States:
//   Idle      nothing pressed
//   Observing pressed while not armed: everything passes (recorder only)
//   Held      pressed while armed: the game holds the key, we watch the charge
//   Latched   one-button mode: the physical key-up was swallowed, the game still
//             holds the key until Release()/Abort(); pressing the key again
//             is ignored
//   Pending   one-button mode, the key went up before the plugin confirmed a
//             Perfect Timing skill started: the key-up is held back until
//             Confirm() (becomes Latched) or Abort() (the key-up is sent). A
//             click that does not start the skill (using a currency item, a
//             menu) is delayed by at most the plugin's short confirm wait.
//   Released  we sent the key-up while the player still holds it physically:
//             swallow until the physical key-up
//   Passive   the watch was aborted while the player still holds the key: pass
//             everything until the physical key-up
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>

namespace PerfectRelease {

inline double NowMs() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration<double, std::milli>(clock::now().time_since_epoch()).count();
}

inline bool IsMouseVk(int vk) {
    return vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON || vk == VK_XBUTTON1 || vk == VK_XBUTTON2;
}

enum class HookState : int { Idle, Observing, Held, Latched, Released, Passive, Pending };

struct HookStatus {
    HookState state = HookState::Idle;
    uint64_t  pressSeq = 0;      // increments on every new physical press seen in the game
    double    pressMs = 0.0;     // NowMs() of that press
    uint64_t  injectFailures = 0;
};

class InputHook {
public:
    static constexpr ULONG_PTR kMagic = 0x50524C53;   // 'PRLS': marks our own injected events

    ~InputHook() { Stop(); }

    void Start(int vk) {
        Stop();
        if (vk <= 0 || vk > 0xFE) return;
        m_vk = vk;
        s_self = this;
        m_started = false;
        {
            std::lock_guard<std::mutex> q(m_qMutex);
            m_qQuit = false;
            m_queue.clear();
        }
        m_injector = std::thread([this] { InjectorMain(); });
        m_thread = std::thread([this] { ThreadMain(); });
        std::unique_lock<std::mutex> lock(m_startMutex);
        m_startCv.wait(lock, [this] { return m_started; });   // the thread id is known (or the hook failed)
    }

    void Stop() {
        if (!m_thread.joinable()) return;
        {
            std::lock_guard<std::timed_mutex> lock(m_mutex);
            if (m_state == HookState::Latched) InjectUpLocked();
            m_state = HookState::Idle;
        }
        const DWORD tid = m_threadId.load();
        if (tid) PostThreadMessageW(tid, WM_QUIT, 0, 0);
        m_thread.join();
        m_threadId = 0;
        s_self = nullptr;
        // The hook is gone: let the injector send what is queued (a latched
        // key-up), then stop it.
        {
            std::lock_guard<std::mutex> q(m_qMutex);
            m_qQuit = true;
        }
        m_qCv.notify_all();
        if (m_injector.joinable()) m_injector.join();
    }

    bool Running() const { return m_threadId.load() != 0; }
    int  BoundKey() const { return m_vk; }

    // Set by the plugin every frame.
    std::atomic<bool> armed{ false };
    std::atomic<bool> oneButton{ false };
    std::atomic<HWND> gameWindow{ nullptr };

    HookStatus Status() {
        std::lock_guard<std::timed_mutex> lock(m_mutex);
        HookStatus s;
        s.state = m_state;
        s.pressSeq = m_pressSeq;
        s.pressMs = m_pressMs;
        s.injectFailures = m_injectFailures.load();
        return s;
    }

    // The perfect moment: let the game see the key-up now.
    bool Release() {
        std::lock_guard<std::timed_mutex> lock(m_mutex);
        if (m_state == HookState::Held) {
            InjectUpLocked();
            m_state = HookState::Released;   // the player still holds the key physically
            return true;
        }
        if (m_state == HookState::Latched || m_state == HookState::Pending) {
            InjectUpLocked();
            m_state = HookState::Idle;
            return true;
        }
        return false;
    }

    // Stop watching this charge without choosing a moment (timeout, focus lost,
    // host automation, not a Perfect Timing skill). A latched or pending key is
    // let go so it never stays stuck.
    void Abort() {
        std::lock_guard<std::timed_mutex> lock(m_mutex);
        if (m_state == HookState::Held) m_state = HookState::Passive;
        else if (m_state == HookState::Latched || m_state == HookState::Pending) { InjectUpLocked(); m_state = HookState::Idle; }
    }


    // The plugin saw this press start a Perfect Timing skill: one-button mode
    // may now keep the key down for it.
    void Confirm(uint64_t pressSeq) {
        std::lock_guard<std::timed_mutex> lock(m_mutex);
        if (pressSeq != m_pressSeq) return;
        m_confirmedSeq = pressSeq;
        if (m_state == HookState::Pending) m_state = HookState::Latched;
    }

private:
    // Returns true to swallow the event.
    //
    // A low-level hook must never stall: Windows waits for it on every mouse or
    // key event of the whole system. So the state lock is only waited for
    // 15 ms (the main thread holds it for microseconds); if it cannot be taken
    // the event passes untouched. Key events are never sent from here (see
    // InjectLocked).
    bool OnKey(bool down) {
        std::unique_lock<std::timed_mutex> lock(m_mutex, std::chrono::milliseconds(15));
        if (!lock.owns_lock()) return false;
        const HookState before = m_state;
        const bool swallow = OnKeyLocked(down);
        (void)before;
        return swallow;
    }

    bool OnKeyLocked(bool down) {
        const HWND game = gameWindow.load();
        // The game, or a POEFixer window (this process: the overlay or the menu).
        // Right after changing a setting the menu still has the focus, and the
        // click into the game is the skill's first press.
        const HWND fg = GetForegroundWindow();
        DWORD fgPid = 0;
        if (fg) GetWindowThreadProcessId(fg, &fgPid);
        const bool inGame = game && (fg == game || fgPid == GetCurrentProcessId());
        switch (m_state) {
        case HookState::Idle:
            if (down && inGame) {
                ++m_pressSeq;
                m_pressMs = NowMs();
                m_state = armed.load() ? HookState::Held : HookState::Observing;
            }
            return false;
        case HookState::Observing:
        case HookState::Passive:
            if (!down) m_state = HookState::Idle;
            return false;
        case HookState::Held:
            if (down) return false;                       // auto-repeat: the game ignores it as usual
            if (oneButton.load() && inGame) {
                // Only a press that started a Perfect Timing skill is kept
                // down. Not confirmed yet: hold the key-up back until the
                // plugin decides (a few frames at most).
                m_state = m_confirmedSeq == m_pressSeq ? HookState::Latched : HookState::Pending;
                return true;
            }
            m_state = HookState::Idle;                    // the player let go before the window
            return false;
        case HookState::Latched:
            // Pressed again while the plugin holds the key: ignored (down and
            // up), the charge goes on. The cancel key releases early.
            return true;
        case HookState::Released:
            if (!down) m_state = HookState::Idle;
            return true;                                  // the game already saw its key-up
        case HookState::Pending:
            // Pressed again before the plugin decided: ignored like in Latched.
            return true;
        }
        return false;
    }

    void InjectUpLocked() { InjectLocked(true); }

    // Queues a key event for the injector thread. SendInput is never called
    // while the state lock is held, nor on the hook thread: Windows can make
    // SendInput wait until the low-level hooks have seen earlier input, and a
    // hook waiting for this lock (or this very thread being the hook) would
    // then deadlock and stall the mouse for the whole system.
    void InjectLocked(bool up) {
        {
            std::lock_guard<std::mutex> q(m_qMutex);
            if (m_queue.size() < 64) m_queue.push_back(up);
        }
        m_qCv.notify_one();
    }

    void InjectorMain() {
        for (;;) {
            bool up;
            {
                std::unique_lock<std::mutex> q(m_qMutex);
                m_qCv.wait(q, [this] { return m_qQuit || !m_queue.empty(); });
                if (m_queue.empty()) return;   // quit, nothing left to send
                up = m_queue.front();
                m_queue.pop_front();
            }
            SendOne(up);
        }
    }

    void SendOne(bool up) {
        INPUT in{};
        if (IsMouseVk(m_vk)) {
            in.type = INPUT_MOUSE;
            in.mi.dwExtraInfo = kMagic;
            switch (m_vk) {
            case VK_LBUTTON:  in.mi.dwFlags = up ? MOUSEEVENTF_LEFTUP : MOUSEEVENTF_LEFTDOWN; break;
            case VK_RBUTTON:  in.mi.dwFlags = up ? MOUSEEVENTF_RIGHTUP : MOUSEEVENTF_RIGHTDOWN; break;
            case VK_MBUTTON:  in.mi.dwFlags = up ? MOUSEEVENTF_MIDDLEUP : MOUSEEVENTF_MIDDLEDOWN; break;
            case VK_XBUTTON1: in.mi.dwFlags = up ? MOUSEEVENTF_XUP : MOUSEEVENTF_XDOWN; in.mi.mouseData = XBUTTON1; break;
            case VK_XBUTTON2: in.mi.dwFlags = up ? MOUSEEVENTF_XUP : MOUSEEVENTF_XDOWN; in.mi.mouseData = XBUTTON2; break;
            }
        } else {
            in.type = INPUT_KEYBOARD;
            in.ki.wVk = static_cast<WORD>(m_vk);
            in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(m_vk, MAPVK_VK_TO_VSC));
            in.ki.dwFlags = (up ? KEYEVENTF_KEYUP : 0) | (IsExtendedVk(m_vk) ? KEYEVENTF_EXTENDEDKEY : 0);
            in.ki.dwExtraInfo = kMagic;
        }
        if (SendInput(1, &in, sizeof(in)) != 1) ++m_injectFailures;
    }

    static bool IsExtendedVk(int vk) {
        switch (vk) {
        case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
        case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: case VK_RCONTROL: case VK_RMENU:
        case VK_DIVIDE: case VK_NUMLOCK:
            return true;
        default:
            return false;
        }
    }

    static LRESULT CALLBACK KeyboardProc(int code, WPARAM wp, LPARAM lp) {
        InputHook* self = s_self;
        if (code == HC_ACTION && self) {
            const auto* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
            if (k->dwExtraInfo != kMagic && static_cast<int>(k->vkCode) == self->m_vk) {
                const bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
                const bool up = wp == WM_KEYUP || wp == WM_SYSKEYUP;
                if ((down || up) && self->OnKey(down)) return 1;
            }
        }
        return CallNextHookEx(nullptr, code, wp, lp);
    }

    static LRESULT CALLBACK MouseProc(int code, WPARAM wp, LPARAM lp) {
        InputHook* self = s_self;
        if (code == HC_ACTION && self) {
            const auto* m = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
            if (m->dwExtraInfo != kMagic) {
                int vk = 0;
                bool down = false;
                switch (wp) {
                case WM_LBUTTONDOWN: vk = VK_LBUTTON; down = true; break;
                case WM_LBUTTONUP:   vk = VK_LBUTTON; break;
                case WM_RBUTTONDOWN: vk = VK_RBUTTON; down = true; break;
                case WM_RBUTTONUP:   vk = VK_RBUTTON; break;
                case WM_MBUTTONDOWN: vk = VK_MBUTTON; down = true; break;
                case WM_MBUTTONUP:   vk = VK_MBUTTON; break;
                case WM_XBUTTONDOWN: down = true; [[fallthrough]];
                case WM_XBUTTONUP:
                    vk = HIWORD(m->mouseData) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2;
                    break;
                }
                if (vk && vk == self->m_vk && self->OnKey(down)) return 1;
            }
        }
        return CallNextHookEx(nullptr, code, wp, lp);
    }

    void ThreadMain() {
        MSG msg;
        PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);   // create the queue first
        HMODULE mod = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&KeyboardProc), &mod);
        HHOOK hook = IsMouseVk(m_vk) ? SetWindowsHookExW(WH_MOUSE_LL, MouseProc, mod, 0)
                                     : SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardProc, mod, 0);
        if (hook) m_threadId = GetCurrentThreadId();
        {
            std::lock_guard<std::mutex> lock(m_startMutex);
            m_started = true;
        }
        m_startCv.notify_all();
        while (hook && GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (hook) UnhookWindowsHookEx(hook);
        m_threadId = 0;
    }

    static inline InputHook* s_self = nullptr;

    int m_vk = 0;
    std::thread m_thread;
    std::atomic<DWORD> m_threadId{ 0 };
    std::mutex m_startMutex;
    std::condition_variable m_startCv;
    bool m_started = false;
    std::timed_mutex m_mutex;
    HookState m_state = HookState::Idle;
    uint64_t m_pressSeq = 0;
    uint64_t m_confirmedSeq = 0;   // the last press confirmed as a Perfect Timing skill
    double m_pressMs = 0.0;
    std::atomic<uint64_t> m_injectFailures{ 0 };
    // Injector thread: key events to send, in order (true = key-up).
    std::thread m_injector;
    std::mutex m_qMutex;
    std::condition_variable m_qCv;
    std::deque<bool> m_queue;
    bool m_qQuit = false;
};

}  // namespace PerfectRelease
