#include "NativeToILMap.h"

#include "Log.h"

#include <algorithm>

namespace {

constexpr ULONG32 NoMapping = 0xFFFFFFFF;
constexpr ULONG32 Prolog = 0xFFFFFFFE;
constexpr ULONG32 Epilog = 0xFFFFFFFD;

constexpr int MaxQueryAttempts = 3;

// Kept free of C++ objects so it can use SEH on Windows, like FrameStore::GetFunctionFromIP.
HRESULT GetReJitId(ICorProfilerInfo4* pInfo, std::uintptr_t ip, ReJITID* pReJitId)
{
    FunctionID functionId = 0;
    HRESULT hr = E_FAIL;
#ifdef _WINDOWS
    __try
    {
#endif
        hr = pInfo->GetFunctionFromIP2(reinterpret_cast<LPCBYTE>(ip), &functionId, pReJitId);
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
    if (FAILED(query(0, &count, nullptr)) || count == 0)
    {
        return {};
    }

    std::vector<T> items;
    for (int attempt = 0; attempt < MaxQueryAttempts; ++attempt)
    {
        items.resize(count);
        auto hr = query(static_cast<ULONG32>(items.size()), &count, items.data());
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
    return std::prev(it)->ILOffset;
}

std::vector<NativeToILMap::Entry> NativeToILMap::FromRuntimeMap(const COR_DEBUG_IL_TO_NATIVE_MAP* map, std::size_t count)
{
    std::vector<Entry> entries;
    entries.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
    {
        auto ilOffset = map[i].ilOffset;
        if (ilOffset == NoMapping || ilOffset == Epilog)
        {
            continue;
        }
        entries.push_back({map[i].nativeStartOffset, ilOffset == Prolog ? 0 : ilOffset});
    }
    std::stable_sort(entries.begin(), entries.end(),
        [](const Entry& a, const Entry& b) { return a.NativeOffset < b.NativeOffset; });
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

std::size_t NativeToILMap::SizeOf(const FunctionMaps& maps)
{
    std::size_t size = sizeof(FunctionID) + sizeof(FunctionMaps) + maps.Versions.capacity() * sizeof(CodeVersion);
    for (const auto& version : maps.Versions)
    {
        size += version.Blocks.capacity() * sizeof(CodeBlock) + version.Map.capacity() * sizeof(Entry);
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
    auto find = [lookupIp](const FunctionMaps& maps) -> std::optional<std::uint32_t> {
        for (const auto& version : maps.Versions)
        {
            if (auto offset = NativeOffsetIn(version, lookupIp))
            {
                return Lookup(version.Map, *offset);
            }
        }
        return std::nullopt;
    };

    std::chrono::steady_clock::time_point now;
    {
        std::lock_guard<std::mutex> lock(_lock);
        auto it = _functions.find(functionId);
        if (it != _functions.end())
        {
            if (auto ilOffset = find(it->second))
            {
                return ilOffset;
            }
            // The IP may belong to a code version compiled after the cache was filled.
            now = std::chrono::steady_clock::now();
            if (now - it->second.LoadedAt < ReloadInterval)
            {
                return std::nullopt;
            }
        }
        else
        {
            now = std::chrono::steady_clock::now();
        }
    }

    // The runtime is queried without holding the lock: RemoveModule runs from a
    // runtime callback and must never wait on a thread that waits on the runtime.
    FunctionMaps maps{moduleId, LoadVersions(functionId, lookupIp), now};
    auto ilOffset = find(maps);
    auto size = SizeOf(maps);

    std::lock_guard<std::mutex> lock(_lock);
    if (auto it = _functions.find(functionId); it != _functions.end())
    {
        _bytes -= SizeOf(it->second);
        _functions.erase(it);
    }
    if (_bytes + size > _maxBytes)
    {
        Log::Debug("NativeToILMap: cache reached ", _bytes, " bytes, clearing it");
        _functions.clear();
        _bytes = 0;
    }
    _bytes += size;
    _functions.emplace(functionId, std::move(maps));
    return ilOffset;
}

void NativeToILMap::RemoveModule(ModuleID moduleId)
{
    std::lock_guard<std::mutex> lock(_lock);
    for (auto it = _functions.begin(); it != _functions.end();)
    {
        if (it->second.Module == moduleId)
        {
            _bytes -= SizeOf(it->second);
            it = _functions.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

std::size_t NativeToILMap::GetMemorySize() const
{
    std::lock_guard<std::mutex> lock(_lock);
    return sizeof(NativeToILMap) + _bytes + _functions.bucket_count() * sizeof(void*);
}

std::vector<NativeToILMap::CodeVersion> NativeToILMap::LoadVersions(FunctionID functionId, std::uintptr_t ip)
{
    std::vector<CodeVersion> versions;

    ReJITID reJitId = 0;
    if (FAILED(GetReJitId(_pProfilerInfo, ip, &reJitId)))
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

    // .NET Framework has no Info9: only the current code version is reachable.
    auto infos = QueryArray<COR_PRF_CODE_INFO>([&](ULONG32 size, ULONG32* pCount, COR_PRF_CODE_INFO* pItems) {
        return _pProfilerInfo->GetCodeInfo2(functionId, size, pCount, pItems);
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
