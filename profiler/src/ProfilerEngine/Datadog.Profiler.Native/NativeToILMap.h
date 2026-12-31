#pragma once

#include "cor.h"
#include "corprof.h"

#include "ModuleUnloads.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

// Maps an instruction pointer inside jitted code to the IL offset it was compiled from.
// One map per native code version (tiers, ReJIT), fetched from the runtime on first use
// and cached. Lookups run on the sample worker threads, never in a signal handler.
class NativeToILMap
{
public:
    // ILOffset of a native range that has no IL.
    static constexpr std::uint32_t Unmapped = 0xFFFFFFFF;

    // Covers native code up to the next entry.
    struct Entry
    {
        std::uint32_t NativeOffset;
        std::uint32_t ILOffset;
    };

    // Past this size a new map is only cached in place of one that is no longer used.
    static constexpr std::size_t DefaultMaxBytes = 16 * 1024 * 1024;

    explicit NativeToILMap(ICorProfilerInfo4* pProfilerInfo, std::size_t maxBytes = DefaultMaxBytes);
    ~NativeToILMap();

    NativeToILMap(const NativeToILMap&) = delete;
    NativeToILMap& operator=(const NativeToILMap&) = delete;

    // isReturnAddress: non-leaf frames hold a return address, which points after the call,
    // so the lookup uses ip - 1 to stay inside the calling statement.
    std::optional<std::uint32_t> GetILOffset(FunctionID functionId, ModuleID moduleId, std::uintptr_t ip, bool isReturnAddress, const ModuleUnloads::Snapshot& unloads);

    void RemoveModule(ModuleID moduleId);

    std::size_t GetMemorySize() const;

    // entries must be sorted by NativeOffset
    static std::optional<std::uint32_t> Lookup(const std::vector<Entry>& entries, std::uint32_t nativeOffset);

    // Converts the runtime map, sorted by native offset: PROLOG maps to IL 0, EPILOG to the
    // code before it, and NO_MAPPING ranges and gaps between ranges to Unmapped.
    static std::vector<Entry> FromRuntimeMap(const COR_DEBUG_IL_TO_NATIVE_MAP* map, std::size_t count);

private:
    struct CodeBlock
    {
        UINT_PTR Start;
        ULONG32 Size;
    };

    struct CodeVersion
    {
        std::vector<CodeBlock> Blocks;
        std::vector<Entry> Map;
    };

    struct FunctionMaps
    {
        ModuleID Module;
        std::vector<CodeVersion> Versions;
        std::chrono::steady_clock::time_point RetryAt{};
        bool Used = true;
    };

    // After a load that did not find the IP, the function is not loaded again for this long.
    static constexpr std::chrono::seconds ReloadInterval{1};

    static std::optional<std::uint32_t> NativeOffsetIn(const CodeVersion& version, std::uintptr_t ip);
    static std::size_t SizeOf(const CodeVersion& version);
    static std::size_t SizeOf(const FunctionMaps& maps);

    // Both are called with _lock held.
    void Store(FunctionID functionId, FunctionMaps maps);
    bool MakeRoom(std::size_t size);

    std::vector<CodeVersion> LoadVersions(FunctionID functionId, std::uintptr_t ip);
    std::vector<CodeBlock> GetBlocks(UINT_PTR codeStart);
    std::vector<Entry> GetMap(UINT_PTR codeStart);

    ICorProfilerInfo4* _pProfilerInfo;
    ICorProfilerInfo9* _pProfilerInfo9 = nullptr;
    std::size_t _maxBytes;

    mutable std::mutex _lock;
    std::unordered_map<FunctionID, FunctionMaps> _functions;
    std::deque<FunctionID> _evictionOrder;
    std::size_t _bytes = 0;
};
