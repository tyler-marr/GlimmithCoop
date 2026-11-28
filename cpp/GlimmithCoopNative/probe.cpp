#define NOMINMAX
#include <Windows.h>

#include "probe.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>

namespace probe
{
    namespace
    {
        constexpr size_t kScanStart = 0x28;               // skip UObject header
        constexpr size_t kMaxBufferBytes = 256 * 1024;

        std::string hex(uint64_t v)
        {
            char buf[32];
            snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(v));
            return buf;
        }

        // Copy memory without crashing on bad pointers. Returns bytes copied.
        size_t safe_copy(void* dst, uintptr_t src, size_t len)
        {
            size_t copied = 0;
            while (copied < len)
            {
                MEMORY_BASIC_INFORMATION mbi{};
                if (!VirtualQuery(reinterpret_cast<void*>(src + copied), &mbi, sizeof(mbi))) break;
                const DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE;
                if (mbi.State != MEM_COMMIT || !(mbi.Protect & readable) || (mbi.Protect & PAGE_GUARD)) break;
                const uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
                const size_t chunk = std::min(len - copied, static_cast<size_t>(region_end - (src + copied)));
                std::memcpy(static_cast<uint8_t*>(dst) + copied, reinterpret_cast<void*>(src + copied), chunk);
                copied += chunk;
            }
            return copied;
        }

        void diff_bytes(std::vector<std::string>& out, const std::string& label, const std::vector<uint8_t>& a,
                        const std::vector<uint8_t>& b, size_t limit_bytes, int max_lines)
        {
            const size_t n = std::min({a.size(), b.size(), limit_bytes});
            int changed = 0;
            for (size_t i = 0; i < n; ++i)
            {
                if (a[i] == b[i]) continue;
                if (changed < max_lines)
                {
                    char buf[160];
                    snprintf(buf, sizeof(buf), "%s byte %s (%zu): %02x -> %02x", label.c_str(), hex(i).c_str(), i, a[i], b[i]);
                    out.emplace_back(buf);
                }
                ++changed;
            }
            if (changed > max_lines) out.push_back(label + " ... " + std::to_string(changed) + " changed bytes total");
        }
    } // namespace

    Snapshot take(uintptr_t object, size_t object_size)
    {
        Snapshot s;
        s.object = object;
        s.bytes.resize(object_size);
        s.bytes.resize(safe_copy(s.bytes.data(), object, object_size));
        for (size_t off = kScanStart; off + 16 <= s.bytes.size(); off += 8)
        {
            uintptr_t data;
            int32_t num, max;
            std::memcpy(&data, &s.bytes[off], 8);
            std::memcpy(&num, &s.bytes[off + 8], 4);
            std::memcpy(&max, &s.bytes[off + 12], 4);
            if (data < 0x10000 || data > 0x00007FFFFFFFFFFF) continue;
            if (num <= 0 || max < num || max > 1'000'000) continue;
            ArrayCandidate c{data, num, max, {}};
            const size_t want = std::min(static_cast<size_t>(max) * 16, kMaxBufferBytes);
            c.bytes.resize(want);
            c.bytes.resize(safe_copy(c.bytes.data(), data, want));
            if (!c.bytes.empty()) s.arrays.emplace(off, std::move(c));
        }
        return s;
    }

    std::vector<std::string> describe(const Snapshot& s)
    {
        std::vector<std::string> out;
        out.push_back("object " + hex(s.object) + ": " + std::to_string(s.arrays.size()) + " TArray-shaped fields");
        for (const auto& [off, c] : s.arrays)
        {
            out.push_back("  +" + hex(off) + " num=" + std::to_string(c.num) + " max=" + std::to_string(c.max) + " data=" + hex(c.data));
        }
        return out;
    }

    std::vector<std::string> diff(const Snapshot& before, const Snapshot& after, int max_per_array)
    {
        std::vector<std::string> out;
        if (before.object != after.object)
        {
            out.push_back("different objects, no diff");
            return out;
        }
        diff_bytes(out, "object", before.bytes, after.bytes, SIZE_MAX, max_per_array);
        for (const auto& [off, a] : after.arrays)
        {
            auto it = before.arrays.find(off);
            const std::string label = "+" + hex(off) + "[num=" + std::to_string(a.num) + "]";
            if (it == before.arrays.end())
            {
                out.push_back(label + " new array");
                continue;
            }
            const auto& b = it->second;
            if (b.data != a.data || b.num != a.num)
            {
                out.push_back(label + " realloc/resize from num=" + std::to_string(b.num));
                continue;
            }
            // Only compare up to Max*16 bytes; element size unknown. Neighbouring heap blocks
            // may show up past the real allocation.
            diff_bytes(out, label, b.bytes, a.bytes, SIZE_MAX, max_per_array);
        }
        return out;
    }

    // ---------------- watchpoint ----------------
    namespace
    {
        constexpr int kMaxFrames = 16;
        constexpr int kMaxHits = 64;

        struct Hit
        {
            uint64_t frames[kMaxFrames];
            int frame_count;
            int32_t value_after;
        };

        Hit g_hits[kMaxHits];
        std::atomic<int> g_hit_count{0};
        std::atomic<int> g_hits_taken{0};
        std::atomic<uintptr_t> g_addr{0};
        PVOID g_veh = nullptr;

        LONG CALLBACK handler(EXCEPTION_POINTERS* ep)
        {
            if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
            CONTEXT* c = ep->ContextRecord;
            if (!(c->Dr6 & 1) || g_addr.load() == 0) return EXCEPTION_CONTINUE_SEARCH;
            c->Dr6 = 0;
            const int slot = g_hit_count.fetch_add(1);
            if (slot < kMaxHits)
            {
                Hit& h = g_hits[slot];
                h.value_after = *reinterpret_cast<int32_t*>(g_addr.load());
                CONTEXT ctx = *c;
                int n = 0;
                for (; n < kMaxFrames && ctx.Rip; ++n)
                {
                    h.frames[n] = ctx.Rip;
                    DWORD64 image_base = 0;
                    auto* fe = RtlLookupFunctionEntry(ctx.Rip, &image_base, nullptr);
                    if (!fe)
                    {
                        ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
                        ctx.Rsp += 8;
                        continue;
                    }
                    PVOID handler_data = nullptr;
                    DWORD64 establisher = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, ctx.Rip, fe, &ctx, &handler_data, &establisher, nullptr);
                }
                h.frame_count = n;
            }
            return EXCEPTION_CONTINUE_EXECUTION;
        }

        bool set_dr0(uint32_t thread_id, uintptr_t addr)
        {
            bool ok = false;
            std::thread worker([&] {
                HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, thread_id);
                if (!t) return;
                if (SuspendThread(t) != static_cast<DWORD>(-1))
                {
                    CONTEXT ctx{};
                    ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
                    if (GetThreadContext(t, &ctx))
                    {
                        if (addr)
                        {
                            ctx.Dr0 = addr;
                            ctx.Dr7 = (ctx.Dr7 & ~0x000F0003ull) | 0x1ull | (0x1ull << 16) | (0x3ull << 18);
                        }
                        else
                        {
                            ctx.Dr0 = 0;
                            ctx.Dr7 &= ~0x000F0003ull;
                        }
                        ok = SetThreadContext(t, &ctx) != 0;
                    }
                    ResumeThread(t);
                }
                CloseHandle(t);
            });
            worker.join();
            return ok;
        }

        std::string describe_address(uint64_t addr)
        {
            HMODULE mod = nullptr;
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCSTR>(addr), &mod))
            {
                char path[MAX_PATH]{};
                GetModuleFileNameA(mod, path, MAX_PATH);
                const char* name = strrchr(path, '\\');
                name = name ? name + 1 : path;
                return std::string(name) + "+" + hex(addr - reinterpret_cast<uint64_t>(mod));
            }
            return hex(addr);
        }
    } // namespace

    void install()
    {
        if (!g_veh) g_veh = AddVectoredExceptionHandler(1, handler);
    }

    void uninstall()
    {
        g_addr = 0;
        if (g_veh) RemoveVectoredExceptionHandler(g_veh);
        g_veh = nullptr;
    }

    bool arm(uint32_t thread_id, uintptr_t addr)
    {
        g_addr = addr;
        return set_dr0(thread_id, addr);
    }

    bool disarm(uint32_t thread_id)
    {
        g_addr = 0;
        return set_dr0(thread_id, 0);
    }

    uintptr_t armed_address()
    {
        return g_addr.load();
    }

    std::vector<std::string> take_new_hits()
    {
        std::vector<std::string> out;
        const int total = std::min(g_hit_count.load(), kMaxHits);
        for (int i = g_hits_taken.load(); i < total; ++i)
        {
            const Hit& h = g_hits[i];
            out.push_back("hit #" + std::to_string(i) + ": value now " + std::to_string(h.value_after));
            for (int f = 0; f < h.frame_count; ++f)
            {
                out.push_back("  #" + std::to_string(f) + " " + describe_address(h.frames[f]));
            }
        }
        g_hits_taken = total;
        return out;
    }
} // namespace probe
