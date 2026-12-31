#include "NativeToILMap.h"

#include <algorithm>
#include <iterator>
#include <tuple>
#include <utility>

namespace {

constexpr ULONG32 NoMapping = 0xFFFFFFFF;
constexpr ULONG32 Prolog = 0xFFFFFFFE;
constexpr ULONG32 Epilog = 0xFFFFFFFD;

constexpr int MaxQueryAttempts = 3;

// Kept free of C++ objects so it can use SEH on Windows, like FrameStore::GetFunctionFromIP.
template <typename F>
HRESULT CallRuntime(const F& call)
{
    HRESULT hr = E_FAIL;
#ifdef _WINDOWS
    __try
    {
#endif
        hr = call();
#ifdef _WINDOWS
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        hr = E_FAIL;
    }
#endif
    return hr;
}

// Calls a runtime "count, then fill" API, retrying when the count grows in between.
template <typename T, typename F>
std::vector<T> QueryArray(F&& query)
{
    ULONG32 count = 0;
    if (FAILED(CallRuntime([&] { return query(0, &count, nullptr); })) || count == 0)
    {
        return {};
    }

    std::vector<T> items;
    for (int attempt = 0; attempt < MaxQueryAttempts; ++attempt)
    {
        items.resize(count);
        auto hr = CallRuntime([&] { return query(static_cast<ULONG32>(items.size()), &count, items.data()); });
        if (SUCCEEDED(hr))
        {
            items.resize(std::min<std::size_t>(count, items.size()));
            return items;
        }
        if (hr != HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) || count <= items.size())
        {
            break;
        }
    }
    return {};
}

} // namespace

NativeToILMap::NativeToILMap(ICorProfilerInfo4* pProfilerInfo, std::size_t maxBytes) :
    _pProfilerInfo{pProfilerInfo},
    _maxBytes{maxBytes}
{
    if (_pProfilerInfo != nullptr)
    {
        _pProfilerInfo->QueryInterface(__uuidof(ICorProfilerInfo9), reinterpret_cast<void**>(&_pProfilerInfo9));
    }
}

NativeToILMap::~NativeToILMap()
{
    if (_pProfilerInfo9 != nullptr)
    {
        _pProfilerInfo9->Release();
        _pProfilerInfo9 = nullptr;
    }
}

std::optional<std::uint32_t> NativeToILMap::Lookup(const std::vector<Entry>& entries, std::uint32_t nativeOffset)
{
    auto it = std::upper_bound(entries.begin(), entries.end(), nativeOffset,
        [](std::uint32_t offset, const Entry& entry) { return offset < entry.NativeOffset; });
    if (it == entries.begin())
    {
        return std::nullopt;
    }
    const auto ilOffset = std::prev(it)->ILOffset;
    return ilOffset == Unmapped ? std::nullopt : std::make_optional(ilOffset);
}

std::vector<NativeToILMap::Entry> NativeToILMap::FromRuntimeMap(const COR_DEBUG_IL_TO_NATIVE_MAP* map, std::size_t count)
{
    std::vector<COR_DEBUG_IL_TO_NATIVE_MAP> ranges(map, map + count);
    std::stable_sort(ranges.begin(), ranges.end(), [](const auto& a, const auto& b) {
        return std::tie(a.nativeStartOffset, a.nativeEndOffset) < std::tie(b.nativeStartOffset, b.nativeEndOffset);
    });

    std::vector<Entry> entries;
    entries.reserve(count + 1);
    // The runtime leaves the end of the last range at 0.
    ULONG32 previousEnd = 0;
    for (const auto& range : ranges)
    {
        if (range.nativeEndOffset != 0 && range.nativeEndOffset == range.nativeStartOffset)
        {
            continue;
        }
        if (previousEnd != 0 && previousEnd < range.nativeStartOffset)
        {
            entries.push_back({previousEnd, Unmapped});
        }

        std::uint32_t ilOffset = range.ilOffset;
        if (ilOffset == NoMapping)
        {
            ilOffset = Unmapped;
        }
        else if (ilOffset == Prolog)
        {
            ilOffset = 0;
        }
        else if (ilOffset == Epilog)
        {
            ilOffset = entries.empty() ? Unmapped : entries.back().ILOffset;
        }
        entries.push_back({range.nativeStartOffset, ilOffset});
        previousEnd = range.nativeEndOffset;
    }
    if (previousEnd != 0)
    {
        entries.push_back({previousEnd, Unmapped});
    }
    return entries;
}

std::optional<std::uint32_t> NativeToILMap::NativeOffsetIn(const CodeVersion& version, std::uintptr_t ip)
{
    // Native offsets continue from the hot block into the cold one.
    std::uint32_t base = 0;
    for (const auto& block : version.Blocks)
    {
        if (ip >= block.Start && ip < block.Start + block.Size)
        {
            return base + static_cast<std::uint32_t>(ip - block.Start);
        }
        base += block.Size;
    }
    return std::nullopt;
}

std::size_t NativeToILMap::SizeOf(const CodeVersion& version)
{
    return sizeof(CodeVersion) + version.Blocks.capacity() * sizeof(CodeBlock) + version.Map.capacity() * sizeof(Entry);
}

std::size_t NativeToILMap::SizeOf(const FunctionMaps& maps)
{
    // The ID is also held by _evictionOrder.
    std::size_t size = 2 * sizeof(FunctionID) + sizeof(FunctionMaps);
    for (const auto& version : maps.Versions)
    {
        size += SizeOf(version);
    }
    return size;
}

std::optional<std::uint32_t> NativeToILMap::GetILOffset(FunctionID functionId, ModuleID moduleId, std::uintptr_t ip, bool isReturnAddress)
{
    if (_pProfilerInfo == nullptr)
    {
        return std::nullopt;
    }

    const auto lookupIp = isReturnAddress ? ip - 1 : ip;
    std::optional<std::uint32_t> ilOffset;
    // Returns whether a version contains the IP, which can still have no IL offset.
    auto find = [lookupIp, &ilOffset](const FunctionMaps& maps) {
        for (const auto& version : maps.Versions)
        {
            if (auto offset = NativeOffsetIn(version, lookupIp))
            {
                ilOffset = Lookup(version.Map, *offset);
                return true;
            }
        }
        return false;
    };

    std::uint64_t unloadCount;
    {
        std::lock_guard<std::mutex> lock(_lock);
        auto it = _functions.find(functionId);
        if (it != _functions.end())
        {
            if (find(it->second))
            {
                it->second.Used = true;
                return ilOffset;
            }
            // The IP may belong to a code version compiled after the cache was filled.
            if (std::chrono::steady_clock::now() < it->second.RetryAt)
            {
                return std::nullopt;
            }
        }
        unloadCount = _unloadCount;
    }

    // The runtime is queried without holding the lock: RemoveModule runs from a
    // runtime callback and must never wait on a thread that waits on the runtime.
    FunctionMaps maps{moduleId, LoadVersions(functionId, lookupIp)};
    if (!find(maps))
    {
        maps.RetryAt = std::chrono::steady_clock::now() + ReloadInterval;
    }

    std::lock_guard<std::mutex> lock(_lock);
    // A module was unloaded meanwhile: these IDs and addresses may already be reused.
    if (unloadCount != _unloadCount)
    {
        return std::nullopt;
    }
    Store(functionId, std::move(maps));
    return ilOffset;
}

void NativeToILMap::Store(FunctionID functionId, FunctionMaps maps)
{
    auto it = _functions.find(functionId);
    if (it == _functions.end())
    {
        const auto size = SizeOf(maps);
        if (MakeRoom(size))
        {
            _bytes += size;
            _functions.emplace(functionId, std::move(maps));
            _evictionOrder.push_back(functionId);
        }
        return;
    }

    // Only one ReJIT ID is loaded at a time and samples can alternate between them,
    // so the versions already known are kept.
    auto& known = it->second;
    known.RetryAt = maps.RetryAt;
    known.Used = true;
    std::erase_if(maps.Versions, [&known](const CodeVersion& loaded) {
        return std::any_of(known.Versions.begin(), known.Versions.end(), [&loaded](const CodeVersion& version) {
            return version.Blocks.front().Start == loaded.Blocks.front().Start;
        });
    });
    std::size_t size = 0;
    for (const auto& version : maps.Versions)
    {
        size += SizeOf(version);
    }
    if (MakeRoom(size))
    {
        _bytes += size;
        std::move(maps.Versions.begin(), maps.Versions.end(), std::back_inserter(known.Versions));
    }
}

bool NativeToILMap::MakeRoom(std::size_t size)
{
    // One step of a clock per call: the oldest entry leaves only if it was not used since
    // its last turn. Scanning more functions than fit then keeps the cached ones.
    if (_bytes + size > _maxBytes && !_evictionOrder.empty())
    {
        const auto functionId = _evictionOrder.front();
        _evictionOrder.pop_front();
        auto it = _functions.find(functionId);
        if (std::exchange(it->second.Used, false))
        {
            _evictionOrder.push_back(functionId);
        }
        else
        {
            _bytes -= SizeOf(it->second);
            _functions.erase(it);
        }
    }
    return _bytes + size <= _maxBytes;
}

void NativeToILMap::RemoveModule(ModuleID moduleId)
{
    std::lock_guard<std::mutex> lock(_lock);
    ++_unloadCount;
    std::erase_if(_functions, [this, moduleId](const auto& function) {
        if (function.second.Module != moduleId)
        {
            return false;
        }
        _bytes -= SizeOf(function.second);
        return true;
    });
    std::erase_if(_evictionOrder, [this](FunctionID functionId) { return _functions.count(functionId) == 0; });
}

std::size_t NativeToILMap::GetMemorySize() const
{
    std::lock_guard<std::mutex> lock(_lock);
    return sizeof(NativeToILMap) + _bytes + _functions.bucket_count() * sizeof(void*);
}

std::vector<NativeToILMap::CodeVersion> NativeToILMap::LoadVersions(FunctionID functionId, std::uintptr_t ip)
{
    std::vector<CodeVersion> versions;

    FunctionID ipFunctionId = 0;
    ReJITID reJitId = 0;
    if (FAILED(CallRuntime([&] { return _pProfilerInfo->GetFunctionFromIP2(reinterpret_cast<LPCBYTE>(ip), &ipFunctionId, &reJitId); })))
    {
        reJitId = 0;
    }

    if (_pProfilerInfo9 != nullptr)
    {
        auto starts = QueryArray<UINT_PTR>([&](ULONG32 size, ULONG32* pCount, UINT_PTR* pItems) {
            return _pProfilerInfo9->GetNativeCodeStartAddresses(functionId, reJitId, size, pCount, pItems);
        });
        for (auto start : starts)
        {
            CodeVersion version{GetBlocks(start), GetMap(start)};
            if (!version.Blocks.empty() && !version.Map.empty())
            {
                versions.push_back(std::move(version));
            }
        }
        if (!versions.empty())
        {
            return versions;
        }
    }

    // .NET Framework has no Info9: only one code version per ReJIT ID is reachable.
    auto infos = QueryArray<COR_PRF_CODE_INFO>([&](ULONG32 size, ULONG32* pCount, COR_PRF_CODE_INFO* pItems) {
        return _pProfilerInfo->GetCodeInfo3(functionId, reJitId, size, pCount, pItems);
    });
    auto map = QueryArray<COR_DEBUG_IL_TO_NATIVE_MAP>([&](ULONG32 size, ULONG32* pCount, COR_DEBUG_IL_TO_NATIVE_MAP* pItems) {
        return _pProfilerInfo->GetILToNativeMapping2(functionId, reJitId, size, pCount, pItems);
    });
    CodeVersion version;
    for (const auto& info : infos)
    {
        version.Blocks.push_back({info.startAddress, static_cast<ULONG32>(info.size)});
    }
    version.Map = FromRuntimeMap(map.data(), map.size());
    if (!version.Blocks.empty() && !version.Map.empty())
    {
        versions.push_back(std::move(version));
    }
    return versions;
}

std::vector<NativeToILMap::CodeBlock> NativeToILMap::GetBlocks(UINT_PTR codeStart)
{
    auto infos = QueryArray<COR_PRF_CODE_INFO>([&](ULONG32 size, ULONG32* pCount, COR_PRF_CODE_INFO* pItems) {
        return _pProfilerInfo9->GetCodeInfo4(codeStart, size, pCount, pItems);
    });
    std::vector<CodeBlock> blocks;
    blocks.reserve(infos.size());
    for (const auto& info : infos)
    {
        blocks.push_back({info.startAddress, static_cast<ULONG32>(info.size)});
    }
    return blocks;
}

std::vector<NativeToILMap::Entry> NativeToILMap::GetMap(UINT_PTR codeStart)
{
    auto map = QueryArray<COR_DEBUG_IL_TO_NATIVE_MAP>([&](ULONG32 size, ULONG32* pCount, COR_DEBUG_IL_TO_NATIVE_MAP* pItems) {
        return _pProfilerInfo9->GetILToNativeMapping3(codeStart, size, pCount, pItems);
    });
    return FromRuntimeMap(map.data(), map.size());
}
