// Unless explicitly stated otherwise all files in this repository are licensed under the Apache 2 License.
// This product includes software developed at Datadog (https://www.datadoghq.com/). Copyright 2022 Datadog, Inc.

#pragma once

#include "cor.h"
#include "corprof.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

// The last module unloads. A lookup takes a snapshot before it resolves an IP, and its result
// must not be cached if the module was unloaded since: its IDs and addresses can be reused.
class ModuleUnloads
{
public:
    static constexpr std::size_t Capacity = 64;

    class Snapshot
    {
    public:
        explicit Snapshot(const ModuleUnloads& unloads) :
            _unloads{unloads},
            _count{unloads._count.load()}
        {
        }

        bool HasPreviousUnloads() const
        {
            return _count != 0;
        }

        // Also true when there were too many unloads since the snapshot to tell.
        bool IsUnloaded(ModuleID moduleId) const
        {
            return _unloads._count.load() != _count && _unloads.IsUnloadedSince(_count, moduleId);
        }

    private:
        const ModuleUnloads& _unloads;
        std::uint64_t _count;
    };

    // Must be called before the module is removed from the caches.
    void Add(ModuleID moduleId)
    {
        std::lock_guard<std::mutex> lock(_lock);
        const auto count = _count.load();
        _modules[count % Capacity] = moduleId;
        _count.store(count + 1);
    }

private:
    bool IsUnloadedSince(std::uint64_t first, ModuleID moduleId) const
    {
        std::lock_guard<std::mutex> lock(_lock);
        const auto count = _count.load();
        if (count - first > Capacity)
        {
            return true;
        }
        for (auto i = first; i != count; ++i)
        {
            if (_modules[i % Capacity] == moduleId)
            {
                return true;
            }
        }
        return false;
    }

    // Taken last, and never held during a runtime call.
    mutable std::mutex _lock;
    std::array<ModuleID, Capacity> _modules{};
    std::atomic<std::uint64_t> _count = 0;
};
