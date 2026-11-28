#pragma once
// Minimal x64 inline hook: overwrite the first `stolen` bytes of a function with an absolute
// jump to a detour, and build a trampoline (stolen bytes + jump back) to call the original.
// Only for functions whose first `stolen` bytes are whole, position-independent instructions
// (checked by the caller against known bytes).

#define NOMINMAX
#include <Windows.h>

#include <cstdint>
#include <cstring>

namespace hook
{
    struct Inline
    {
        uintptr_t target{};
        size_t stolen{};
        uint8_t original[32]{};
        void* trampoline{};
        bool installed{};
    };

    inline void write_abs_jump(uint8_t* at, uintptr_t dest)
    {
        // jmp qword ptr [rip+0] ; dq dest
        at[0] = 0xFF;
        at[1] = 0x25;
        std::memset(at + 2, 0, 4);
        std::memcpy(at + 6, &dest, 8);
    }

    // stolen must be >= 14 and cover whole instructions.
    inline bool install(Inline& h, uintptr_t target, size_t stolen, void* detour)
    {
        if (h.installed || stolen < 14 || stolen > sizeof(h.original)) return false;
        auto* tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!tramp) return false;
        std::memcpy(h.original, reinterpret_cast<void*>(target), stolen);
        std::memcpy(tramp, h.original, stolen);
        write_abs_jump(tramp + stolen, target + stolen);

        DWORD old = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(target), stolen, PAGE_EXECUTE_READWRITE, &old))
        {
            VirtualFree(tramp, 0, MEM_RELEASE);
            return false;
        }
        auto* p = reinterpret_cast<uint8_t*>(target);
        write_abs_jump(p, reinterpret_cast<uintptr_t>(detour));
        for (size_t i = 14; i < stolen; ++i) p[i] = 0x90; // nop
        VirtualProtect(reinterpret_cast<void*>(target), stolen, old, &old);
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(target), stolen);

        h.target = target;
        h.stolen = stolen;
        h.trampoline = tramp;
        h.installed = true;
        return true;
    }

    // Restores the original bytes. The trampoline is leaked on purpose: another thread could
    // still be inside it.
    inline void uninstall(Inline& h)
    {
        if (!h.installed) return;
        DWORD old = 0;
        if (VirtualProtect(reinterpret_cast<void*>(h.target), h.stolen, PAGE_EXECUTE_READWRITE, &old))
        {
            std::memcpy(reinterpret_cast<void*>(h.target), h.original, h.stolen);
            VirtualProtect(reinterpret_cast<void*>(h.target), h.stolen, old, &old);
            FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(h.target), h.stolen);
        }
        h.installed = false;
    }
} // namespace hook
