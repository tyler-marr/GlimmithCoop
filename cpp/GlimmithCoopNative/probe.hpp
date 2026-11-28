#pragma once
// Reverse-engineering helpers used during development:
//  - memory snapshots of a UObject plus every TArray-shaped field, and byte diffs between them
//  - a hardware write watchpoint (Dr0) that records call stacks of whatever writes an address

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace probe
{
    struct ArrayCandidate
    {
        uintptr_t data{};
        int32_t num{};
        int32_t max{};
        std::vector<uint8_t> bytes;
    };

    struct Snapshot
    {
        uintptr_t object{};
        std::vector<uint8_t> bytes;
        std::map<size_t, ArrayCandidate> arrays;  // keyed by field offset
    };

    Snapshot take(uintptr_t object, size_t object_size);
    std::vector<std::string> describe(const Snapshot& s);
    std::vector<std::string> diff(const Snapshot& before, const Snapshot& after, int max_per_array = 24);

    // Watchpoint. install() once; arm()/disarm() from any thread except the watched one.
    void install();
    void uninstall();
    bool arm(uint32_t thread_id, uintptr_t addr);  // 4-byte write watch
    bool disarm(uint32_t thread_id);
    uintptr_t armed_address();
    std::vector<std::string> take_new_hits();    // formatted call stacks since last call
} // namespace probe
