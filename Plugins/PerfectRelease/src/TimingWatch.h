// TimingWatch: reads the game's own Perfect Timing state.
//
// Every Perfect Timing skill (Snipe, Perfect Strike, Gathering Storm, Perfect
// Draw, Stormhunt, Windcaller, ...) creates a small helper object when its use
// starts and keeps it in the action's list of parts (action+0x338 begin,
// +0x340 end, 16-byte entries {u16 type = 0x0B, pointer}). The helper:
//   +0x00 vtable
//   +0x34 int state: 0 charging, 1 the window opened, 2 the flash plays (about
//         65 ms later, with the window's countdown), 3 the countdown ran out
//
// The vtable is located through the code of the helper's event handler (slot
// 16), so a patch that only moves things keeps working. The pointer from the
// player's Actor component to the current action is found at the first charge
// of each session: a pointer in the Actor (or the entity) whose target holds a
// helper. That takes a few milliseconds, so any charge works, short ones too.
//
// The game process is opened read-only (PROCESS_QUERY_INFORMATION |
// PROCESS_VM_READ); nothing is ever written to it.
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "InputHook.h"   // NowMs

namespace PerfectRelease {

class TimingWatch {
public:
    enum class Status : int {
        Stopped,       // not started (not in game)
        Starting,      // reading the game's code
        NoAccess,      // OpenProcess failed
        Unsupported,   // the helper's code or vtable was not found: the game changed
        Ready,         // waiting for the first charge of a Perfect Timing skill
        Learned,       // the player's action is known
    };

    struct Sample {
        bool valid = false;   // the current action has a Perfect Timing helper
        int state = -1;
        uint64_t helper = 0;  // its address: a new use of the skill has a new helper
    };

    ~TimingWatch() { Stop(); }

    void Start(DWORD pid, uint64_t moduleBase) {
        Stop();
        m_pid = pid;
        m_moduleBase = moduleBase;
        m_status = Status::Starting;
        m_quit = false;
        m_worker = std::thread([this] { Run(); });
    }
    void Stop() {
        m_quit = true;
        if (m_worker.joinable()) m_worker.join();
        if (m_proc) { CloseHandle(m_proc); m_proc = nullptr; }
        m_vtable = 0;
        m_actionOffset = -1;
        m_status = Status::Stopped;
    }

    Status GetStatus() const { return m_status.load(); }
    bool Learned() const { return m_actionOffset.load() >= 0; }

    // Main thread, every frame: who to look at while a charge is on.
    void SetCharge(bool charging, uint64_t actor, uint64_t entity) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_charging = charging;
        m_actor = actor;
        m_entity = entity;
    }

    // The helper of the player's current action.
    Sample ReadNow(uint64_t actor, uint64_t entity) {
        Sample s;
        const uint64_t vt = m_vtable.load();
        const int64_t off = m_actionOffset.load();
        if (!m_proc || !vt || off < 0) return s;
        const uint64_t root = m_actionRoot.load() == 0 ? actor : entity;
        uint64_t action = 0;
        if (!Plausible(root) || !ReadQ(root + static_cast<uint64_t>(off), &action) || !Plausible(action)) return s;
        const uint64_t obj = HelperOf(action, vt);
        if (!obj) return s;
        int32_t state = -1;
        if (!Read(obj + 0x34, &state, 4)) return s;
        s.valid = true;
        s.state = state;
        s.helper = obj;
        return s;
    }

private:
    static constexpr uint64_t kPartsOffset = 0x338;   // action: list of parts
    static constexpr uint16_t kPartType = 0x0B;
    static constexpr size_t kRootSpan = 0x1000;       // bytes of the Actor / entity searched for the action

    struct Region { uint64_t base; size_t size; };

    static bool Plausible(uint64_t p) { return p >= 0x10000 && p < 0x7FFFFFFF0000ull && (p & 7) == 0; }

    bool Read(uint64_t addr, void* buf, size_t n) const {
        SIZE_T got = 0;
        return ReadProcessMemory(m_proc, reinterpret_cast<LPCVOID>(addr), buf, n, &got) && got == n;
    }
    bool ReadQ(uint64_t addr, uint64_t* v) const { return Read(addr, v, 8); }

    // The action's helper: the part of type 0x0B whose vtable matches.
    uint64_t HelperOf(uint64_t action, uint64_t vt) const {
        uint64_t range[2];
        if (!Read(action + kPartsOffset, range, sizeof(range))) return 0;
        if (!Plausible(range[0]) || range[1] < range[0] || range[1] - range[0] > 64 * 16) return 0;
        const size_t n = static_cast<size_t>((range[1] - range[0]) / 16);
        if (n == 0) return 0;
        std::vector<uint8_t> e(n * 16);
        if (!Read(range[0], e.data(), e.size())) return 0;
        for (size_t i = 0; i < n; ++i) {
            uint16_t type;
            uint64_t obj;
            std::memcpy(&type, &e[i * 16], 2);
            std::memcpy(&obj, &e[i * 16 + 8], 8);
            if (type != kPartType || !Plausible(obj)) continue;
            uint64_t v = 0;
            if (ReadQ(obj, &v) && v == vt) return obj;
        }
        return 0;
    }

    // ---- Locating the vtable from the game's code.
    // The helper's event handler starts with
    //   48 89 5C 24 08 57 48 83 EC 20       push / sub rsp
    //   B8 8D 9B 00 00 48 8B FA 48 8B D9    mov eax, 0x9B8D; mov rdi, rdx; mov rbx, rcx
    //   66 39 42 38 75 06 48 8B 01 FF 50 70 cmp [rdx+0x38], ax; jne; call [rax+0x70]
    //   B8 40 E4 00 00                      mov eax, 0xE440
    // and is slot 16 of the vtable (vtable + 0x80).
    uint64_t FindVtable() {
        IMAGE_DOS_HEADER dos{};
        if (!Read(m_moduleBase, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE) return 0;
        IMAGE_NT_HEADERS64 nt{};
        if (!Read(m_moduleBase + dos.e_lfanew, &nt, sizeof(nt)) || nt.Signature != IMAGE_NT_SIGNATURE) return 0;
        const uint64_t secAt = m_moduleBase + dos.e_lfanew + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) +
                               nt.FileHeader.SizeOfOptionalHeader;
        std::vector<IMAGE_SECTION_HEADER> secs(nt.FileHeader.NumberOfSections);
        if (secs.empty() || !Read(secAt, secs.data(), secs.size() * sizeof(IMAGE_SECTION_HEADER))) return 0;
        Region text{ 0, 0 }, rdata{ 0, 0 };
        for (const auto& s : secs) {
            const std::string name(reinterpret_cast<const char*>(s.Name), strnlen(reinterpret_cast<const char*>(s.Name), 8));
            const Region r{ m_moduleBase + s.VirtualAddress, s.Misc.VirtualSize };
            if (name == ".text") text = r;
            if (name == ".rdata") rdata = r;
        }
        if (!text.size || !rdata.size) return 0;

        static const uint8_t sig[] = { 0xB8, 0x8D, 0x9B, 0x00, 0x00, 0x48, 0x8B, 0xFA, 0x48, 0x8B, 0xD9, 0x66, 0x39,
                                       0x42, 0x38, 0x75, 0x06, 0x48, 0x8B, 0x01, 0xFF, 0x50, 0x70, 0xB8, 0x40, 0xE4,
                                       0x00, 0x00 };
        static const uint8_t prologue[] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20 };
        std::vector<uint64_t> handlers;
        ScanSection(text, [&](uint64_t at, const uint8_t* p, size_t n, size_t own) {
            const uint8_t* end = p + n;
            for (const uint8_t* s = p; (s = std::search(s, end, std::begin(sig), std::end(sig))) != end; ++s) {
                if (static_cast<size_t>(s - p) >= own) break;
                const uint64_t h = at + (s - p) - sizeof(prologue);
                uint8_t b[sizeof(prologue)];
                if (Read(h, b, sizeof(b)) && std::memcmp(b, prologue, sizeof(b)) == 0) handlers.push_back(h);
            }
        });
        if (handlers.size() != 1) return 0;
        const uint64_t handler = handlers[0];
        std::vector<uint64_t> slots;
        ScanSection(rdata, [&](uint64_t at, const uint8_t* p, size_t, size_t own) {
            for (size_t i = 0; i + 8 <= own; i += 8) {
                uint64_t v;
                std::memcpy(&v, p + i, 8);
                if (v == handler) slots.push_back(at + i);
            }
        });
        auto inText = [&](uint64_t v) { return v >= text.base && v < text.base + text.size; };
        for (uint64_t slot : slots) {
            const uint64_t vt = slot - 0x80;
            uint64_t s0 = 0, s11 = 0;
            if (ReadQ(vt, &s0) && ReadQ(vt + 0x58, &s11) && inText(s0) && inText(s11)) return vt;
        }
        return 0;
    }

    template <class Fn>
    void ScanSection(const Region& r, Fn fn) {
        constexpr size_t kChunk = 4u << 20, kOverlap = 64;
        std::vector<uint8_t> buf(kChunk + kOverlap);
        for (size_t off = 0; off < r.size && !m_quit; off += kChunk) {
            const size_t n = (std::min)(kChunk + kOverlap, r.size - off);
            SIZE_T got = 0;
            if (!ReadProcessMemory(m_proc, reinterpret_cast<LPCVOID>(r.base + off), buf.data(), n, &got) || !got) continue;
            fn(r.base + off, buf.data(), static_cast<size_t>(got), (std::min)(static_cast<size_t>(got), kChunk));
        }
    }

    // ---- Finding the player's action: a pointer in the Actor component (or
    // the entity) whose target holds a helper.
    bool Learn(uint64_t vt, uint64_t actor, uint64_t entity) {
        const uint64_t roots[2] = { actor, entity };
        std::vector<uint8_t> b(kRootSpan);
        for (int r = 0; r < 2; ++r) {
            if (!Plausible(roots[r])) continue;
            SIZE_T got = 0;
            if (!ReadProcessMemory(m_proc, reinterpret_cast<LPCVOID>(roots[r]), b.data(), b.size(), &got)) continue;
            for (size_t i = 0; i + 8 <= got; i += 8) {
                uint64_t p;
                std::memcpy(&p, &b[i], 8);
                if (!Plausible(p) || !HelperOf(p, vt)) continue;
                m_actionRoot = r;
                m_actionOffset = static_cast<int64_t>(i);
                return true;
            }
        }
        return false;
    }

    void Run() {
        m_proc = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, m_pid);
        if (!m_proc) { m_status = Status::NoAccess; return; }
        const uint64_t vt = FindVtable();
        if (!vt) { m_status = Status::Unsupported; return; }
        m_vtable = vt;
        m_status = Status::Ready;
        while (!m_quit && !Learned()) {
            bool charging;
            uint64_t actor, entity;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                charging = m_charging;
                actor = m_actor;
                entity = m_entity;
            }
            if (charging && Learn(vt, actor, entity)) {
                m_status = Status::Learned;
                break;
            }
            Sleep(charging ? 10 : 50);
        }
    }

    DWORD m_pid = 0;
    uint64_t m_moduleBase = 0;
    HANDLE m_proc = nullptr;
    std::thread m_worker;
    std::atomic<bool> m_quit{ true };
    std::atomic<Status> m_status{ Status::Stopped };
    std::atomic<uint64_t> m_vtable{ 0 };
    std::atomic<int> m_actionRoot{ 0 };        // 0 = Actor component, 1 = entity
    std::atomic<int64_t> m_actionOffset{ -1 };

    std::mutex m_mutex;
    bool m_charging = false;
    uint64_t m_actor = 0, m_entity = 0;
};

}  // namespace PerfectRelease
