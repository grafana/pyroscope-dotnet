#include "gtest/gtest.h"
#include "gmock/gmock.h"

#include "NativeToILMap.h"
#include "MockProfilerInfo.h"

#include <algorithm>
#include <functional>
#include <map>
#include <utility>
#include <vector>

using namespace testing;

namespace {

constexpr ULONG32 NoMapping = 0xFFFFFFFF;
constexpr ULONG32 Prolog = 0xFFFFFFFE;
constexpr ULONG32 Epilog = 0xFFFFFFFD;

constexpr FunctionID Function = 0xF1;
ModuleUnloads Unloads;
constexpr ModuleID Module = 0xA1;
constexpr ModuleID OtherModule = 0xA2;

// Hot block at 0x1000 (0x40 bytes), cold block at 0x5000 (0x20 bytes).
constexpr UINT_PTR HotStart = 0x1000;
constexpr UINT_PTR ColdStart = 0x5000;

const std::vector<COR_PRF_CODE_INFO> Blocks{{HotStart, 0x40}, {ColdStart, 0x20}};

// Cold block offsets continue after the hot block: native 0x48 is ColdStart + 0x08.
const std::vector<COR_DEBUG_IL_TO_NATIVE_MAP> RuntimeMap{
    {Prolog, 0x00, 0x10},
    {0x02, 0x10, 0x28},
    {NoMapping, 0x28, 0x2c},
    {0x02, 0x2c, 0x30},
    {0x08, 0x30, 0x40},
    {0x10, 0x48, 0x58},
    {Epilog, 0x58, 0},
};

template <typename T>
HRESULT Fill(const std::vector<T>& items, ULONG32 size, ULONG32* pCount, T* pItems)
{
    *pCount = static_cast<ULONG32>(items.size());
    if (pItems == nullptr || size == 0)
    {
        return S_OK;
    }
    if (size < items.size())
    {
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }
    std::copy(items.begin(), items.end(), pItems);
    return S_OK;
}

void ExpectInfo9Runtime(MockProfilerInfo& profiler, int loads)
{
    profiler.supportsInfo9 = true;
    const std::vector<UINT_PTR> starts{HotStart};

    EXPECT_CALL(profiler, GetFunctionFromIP2(_, _, _))
        .Times(loads)
        .WillRepeatedly([](LPCBYTE, FunctionID* pFunctionId, ReJITID* pReJitId) {
            *pFunctionId = Function;
            *pReJitId = 0;
            return S_OK;
        });
    EXPECT_CALL(profiler, GetNativeCodeStartAddresses(Function, 0, _, _, _))
        .Times(loads * 2)
        .WillRepeatedly([starts](FunctionID, ReJITID, ULONG32 size, ULONG32* pCount, UINT_PTR* pItems) {
            return Fill(starts, size, pCount, pItems);
        });
    EXPECT_CALL(profiler, GetCodeInfo4(HotStart, _, _, _))
        .Times(loads * 2)
        .WillRepeatedly([](UINT_PTR, ULONG32 size, ULONG32* pCount, COR_PRF_CODE_INFO* pItems) {
            return Fill(Blocks, size, pCount, pItems);
        });
    EXPECT_CALL(profiler, GetILToNativeMapping3(HotStart, _, _, _))
        .Times(loads * 2)
        .WillRepeatedly([](UINT_PTR, ULONG32 size, ULONG32* pCount, COR_DEBUG_IL_TO_NATIVE_MAP* pItems) {
            return Fill(RuntimeMap, size, pCount, pItems);
        });
}

// Runtime with one code block of 0x40 bytes per code version. Counts the calls it gets.
class FakeRuntime : public NiceMock<MockProfilerInfo>
{
public:
    struct Version
    {
        FunctionID Function;
        ReJITID ReJitId;
        std::uint32_t ILOffset;
    };

    explicit FakeRuntime(bool hasInfo9)
    {
        supportsInfo9 = hasInfo9;
        ON_CALL(*this, GetFunctionFromIP2(_, _, _)).WillByDefault([this](LPCBYTE ip, FunctionID* pFunctionId, ReJITID* pReJitId) {
            ++Calls;
            const auto& version = VersionAt(reinterpret_cast<UINT_PTR>(ip));
            *pFunctionId = version.Function;
            *pReJitId = version.ReJitId;
            return S_OK;
        });
        ON_CALL(*this, GetNativeCodeStartAddresses(_, _, _, _, _))
            .WillByDefault([this](FunctionID functionId, ReJITID reJitId, ULONG32 size, ULONG32* pCount, UINT_PTR* pItems) {
                ++Calls;
                return Fill(std::vector<UINT_PTR>{StartOf(functionId, reJitId)}, size, pCount, pItems);
            });
        ON_CALL(*this, GetCodeInfo4(_, _, _, _)).WillByDefault([this](UINT_PTR start, ULONG32 size, ULONG32* pCount, COR_PRF_CODE_INFO* pItems) {
            ++Calls;
            return Fill(std::vector<COR_PRF_CODE_INFO>{{start, 0x40}}, size, pCount, pItems);
        });
        ON_CALL(*this, GetILToNativeMapping3(_, _, _, _))
            .WillByDefault([this](UINT_PTR start, ULONG32 size, ULONG32* pCount, COR_DEBUG_IL_TO_NATIVE_MAP* pItems) {
                ++Calls;
                auto map = MapOf(VersionAt(start));
                if (OnMapRead)
                {
                    OnMapRead();
                }
                return Fill(map, size, pCount, pItems);
            });
        // Like the runtime, GetCodeInfo2 only knows the original code.
        ON_CALL(*this, GetCodeInfo2(_, _, _, _))
            .WillByDefault([this](FunctionID functionId, ULONG32 size, ULONG32* pCount, COR_PRF_CODE_INFO* pItems) {
                return Fill(std::vector<COR_PRF_CODE_INFO>{{StartOf(functionId, 0), 0x40}}, size, pCount, pItems);
            });
        ON_CALL(*this, GetCodeInfo3(_, _, _, _, _))
            .WillByDefault([this](FunctionID functionId, ReJITID reJitId, ULONG32 size, ULONG32* pCount, COR_PRF_CODE_INFO* pItems) {
                return Fill(std::vector<COR_PRF_CODE_INFO>{{StartOf(functionId, reJitId), 0x40}}, size, pCount, pItems);
            });
        ON_CALL(*this, GetILToNativeMapping2(_, _, _, _, _))
            .WillByDefault([this](FunctionID functionId, ReJITID reJitId, ULONG32 size, ULONG32* pCount, COR_DEBUG_IL_TO_NATIVE_MAP* pItems) {
                ++Calls;
                return Fill(MapOf(VersionAt(StartOf(functionId, reJitId))), size, pCount, pItems);
            });
    }

    std::map<UINT_PTR, Version> Versions;
    std::function<void()> OnMapRead;
    int Calls = 0;

private:
    static std::vector<COR_DEBUG_IL_TO_NATIVE_MAP> MapOf(const Version& version)
    {
        return {{Prolog, 0x00, 0x08}, {version.ILOffset, 0x08, 0}};
    }

    const Version& VersionAt(UINT_PTR ip) const
    {
        return std::prev(Versions.upper_bound(ip))->second;
    }

    UINT_PTR StartOf(FunctionID functionId, ReJITID reJitId) const
    {
        auto it = std::find_if(Versions.begin(), Versions.end(), [&](const auto& version) {
            return version.second.Function == functionId && version.second.ReJitId == reJitId;
        });
        return it->first;
    }
};

// Looks up functions first to last once each and returns the number of runtime calls it took.
int Scan(NativeToILMap& map, FakeRuntime& runtime, FunctionID first, FunctionID last)
{
    const auto before = runtime.Calls;
    for (auto function = first; function <= last; ++function)
    {
        EXPECT_EQ(map.GetILOffset(function, Module, function * 0x100 + 0x10, false, ModuleUnloads::Snapshot(Unloads)), function);
    }
    return runtime.Calls - before;
}

void AddFunctions(FakeRuntime& runtime, FunctionID first, FunctionID last)
{
    for (auto function = first; function <= last; ++function)
    {
        runtime.Versions[function * 0x100] = {function, 0, static_cast<std::uint32_t>(function)};
    }
}

std::size_t SizeOfOneFunction()
{
    FakeRuntime runtime(true);
    AddFunctions(runtime, 1, 2);
    NativeToILMap map(&runtime);
    Scan(map, runtime, 1, 1); // also allocates the buckets
    const auto before = map.GetMemorySize();
    Scan(map, runtime, 2, 2);
    return map.GetMemorySize() - before;
}

} // namespace

TEST(NativeToILMapTest, Lookup_UsesTheLastEntryAtOrBeforeTheOffset)
{
    std::vector<NativeToILMap::Entry> entries{{0x00, 0x00}, {0x10, 0x02}, {0x30, 0x08}};

    EXPECT_EQ(NativeToILMap::Lookup(entries, 0x00), 0x00u);
    EXPECT_EQ(NativeToILMap::Lookup(entries, 0x0f), 0x00u);
    EXPECT_EQ(NativeToILMap::Lookup(entries, 0x10), 0x02u);
    EXPECT_EQ(NativeToILMap::Lookup(entries, 0x2f), 0x02u);
    EXPECT_EQ(NativeToILMap::Lookup(entries, 0x30), 0x08u);
    EXPECT_EQ(NativeToILMap::Lookup(entries, 0x1000), 0x08u);
}

TEST(NativeToILMapTest, Lookup_OffsetBeforeFirstEntryHasNoILOffset)
{
    std::vector<NativeToILMap::Entry> entries{{0x10, 0x02}};

    EXPECT_FALSE(NativeToILMap::Lookup(entries, 0x0f).has_value());
    EXPECT_FALSE(NativeToILMap::Lookup({}, 0x00).has_value());
}

TEST(NativeToILMapTest, FromRuntimeMap_KeepsUnmappedRangesAndMapsPrologAndEpilog)
{
    std::vector<COR_DEBUG_IL_TO_NATIVE_MAP> unsorted{
        {0x08, 0x30, 0x40},
        {Epilog, 0x58, 0},
        {Prolog, 0x00, 0x10},
        {0x30, 0x30, 0x30}, // no native code
        {NoMapping, 0x2c, 0x30},
        {0x02, 0x10, 0x2c},
    };

    auto entries = NativeToILMap::FromRuntimeMap(unsorted.data(), unsorted.size());

    std::vector<std::pair<std::uint32_t, std::uint32_t>> actual;
    for (const auto& entry : entries)
    {
        actual.emplace_back(entry.NativeOffset, entry.ILOffset);
    }
    constexpr auto Unmapped = NativeToILMap::Unmapped;
    EXPECT_THAT(actual, ElementsAre(
        Pair(0x00, 0x00), Pair(0x10, 0x02), Pair(0x2c, Unmapped), Pair(0x30, 0x08),
        // nothing covers [0x40, 0x58), and the epilog is attributed to the range before it
        Pair(0x40, Unmapped), Pair(0x58, Unmapped)));
}

TEST(NativeToILMapTest, FromRuntimeMap_GapsHaveNoILOffset)
{
    std::vector<COR_DEBUG_IL_TO_NATIVE_MAP> ranges{{0x01, 0, 8}, {NoMapping, 8, 16}, {0x02, 16, 24}, {0x03, 32, 40}};

    auto entries = NativeToILMap::FromRuntimeMap(ranges.data(), ranges.size());

    EXPECT_EQ(NativeToILMap::Lookup(entries, 7), 0x01u);
    EXPECT_FALSE(NativeToILMap::Lookup(entries, 8).has_value());
    EXPECT_FALSE(NativeToILMap::Lookup(entries, 10).has_value());
    EXPECT_FALSE(NativeToILMap::Lookup(entries, 15).has_value());
    EXPECT_EQ(NativeToILMap::Lookup(entries, 16), 0x02u);
    EXPECT_FALSE(NativeToILMap::Lookup(entries, 24).has_value());
    EXPECT_EQ(NativeToILMap::Lookup(entries, 32), 0x03u);
    EXPECT_FALSE(NativeToILMap::Lookup(entries, 40).has_value());
}

TEST(NativeToILMapTest, GetILOffset_MapsHotAndColdBlocksOfACodeVersion)
{
    MockProfilerInfo profiler;
    ExpectInfo9Runtime(profiler, 1);
    NativeToILMap map(&profiler);

    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x04, false, ModuleUnloads::Snapshot(Unloads)), 0x00u);
    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x10, false, ModuleUnloads::Snapshot(Unloads)), 0x02u);
    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x20, false, ModuleUnloads::Snapshot(Unloads)), 0x02u);
    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x30, false, ModuleUnloads::Snapshot(Unloads)), 0x08u);
    // native offset 0x48 lives in the cold block
    EXPECT_EQ(map.GetILOffset(Function, Module, ColdStart + 0x08, false, ModuleUnloads::Snapshot(Unloads)), 0x10u);
    // the epilog is attributed to the statement before it
    EXPECT_EQ(map.GetILOffset(Function, Module, ColdStart + 0x18, false, ModuleUnloads::Snapshot(Unloads)), 0x10u);
}

TEST(NativeToILMapTest, GetILOffset_UnmappedCodeHasNoILOffsetAndIsNotReloaded)
{
    MockProfilerInfo profiler;
    ExpectInfo9Runtime(profiler, 1);
    NativeToILMap map(&profiler);

    for (int i = 0; i < 10; ++i)
    {
        EXPECT_FALSE(map.GetILOffset(Function, Module, HotStart + 0x2a, false, ModuleUnloads::Snapshot(Unloads)).has_value());
        EXPECT_FALSE(map.GetILOffset(Function, Module, ColdStart, false, ModuleUnloads::Snapshot(Unloads)).has_value());
    }
}

TEST(NativeToILMapTest, GetILOffset_ReturnAddressLooksUpTheCallInstruction)
{
    MockProfilerInfo profiler;
    ExpectInfo9Runtime(profiler, 1);
    NativeToILMap map(&profiler);

    // A call ending at native 0x2f returns to 0x30, the first byte of the next statement.
    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x30, true, ModuleUnloads::Snapshot(Unloads)), 0x02u);
    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x30, false, ModuleUnloads::Snapshot(Unloads)), 0x08u);
}

TEST(NativeToILMapTest, GetILOffset_QueriesTheRuntimeOncePerFunction)
{
    MockProfilerInfo profiler;
    ExpectInfo9Runtime(profiler, 1);
    NativeToILMap map(&profiler);

    for (int i = 0; i < 100; ++i)
    {
        EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x10, false, ModuleUnloads::Snapshot(Unloads)), 0x02u);
    }
}

TEST(NativeToILMapTest, GetILOffset_IpOutsideKnownVersionsIsNotReloadedOnEverySample)
{
    MockProfilerInfo profiler;
    ExpectInfo9Runtime(profiler, 2); // the second one looks for a new code version
    NativeToILMap map(&profiler);

    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x10, false, ModuleUnloads::Snapshot(Unloads)), 0x02u);
    for (int i = 0; i < 100; ++i)
    {
        EXPECT_FALSE(map.GetILOffset(Function, Module, 0x9000, false, ModuleUnloads::Snapshot(Unloads)).has_value());
    }
}

TEST(NativeToILMapTest, RemoveModule_DropsItsMapsAndFreesMemory)
{
    MockProfilerInfo profiler;
    ExpectInfo9Runtime(profiler, 2);
    NativeToILMap map(&profiler);

    auto emptySize = map.GetMemorySize();
    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x10, false, ModuleUnloads::Snapshot(Unloads)), 0x02u);
    auto filledSize = map.GetMemorySize();
    EXPECT_GT(filledSize, emptySize);

    map.RemoveModule(OtherModule);
    EXPECT_EQ(map.GetMemorySize(), filledSize);

    map.RemoveModule(Module);
    EXPECT_LT(map.GetMemorySize(), filledSize);

    // reloaded from the runtime after the module was removed
    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x10, false, ModuleUnloads::Snapshot(Unloads)), 0x02u);
}

TEST(NativeToILMapTest, GetILOffset_StaysUnderTheMemoryCap)
{
    MockProfilerInfo profiler;
    ExpectInfo9Runtime(profiler, 1);
    NativeToILMap uncapped(&profiler);
    EXPECT_EQ(uncapped.GetILOffset(Function, Module, HotStart + 0x10, false, ModuleUnloads::Snapshot(Unloads)), 0x02u);
    auto oneFunction = uncapped.GetMemorySize() - sizeof(NativeToILMap);

    MockProfilerInfo capped;
    capped.supportsInfo9 = true;
    EXPECT_CALL(capped, GetFunctionFromIP2(_, _, _)).WillRepeatedly([](LPCBYTE ip, FunctionID* pFunctionId, ReJITID* pReJitId) {
        *pFunctionId = 0;
        *pReJitId = 0;
        return S_OK;
    });
    EXPECT_CALL(capped, GetNativeCodeStartAddresses(_, _, _, _, _))
        .WillRepeatedly([](FunctionID, ReJITID, ULONG32 size, ULONG32* pCount, UINT_PTR* pItems) {
            return Fill(std::vector<UINT_PTR>{HotStart}, size, pCount, pItems);
        });
    EXPECT_CALL(capped, GetCodeInfo4(_, _, _, _)).WillRepeatedly([](UINT_PTR, ULONG32 size, ULONG32* pCount, COR_PRF_CODE_INFO* pItems) {
        return Fill(Blocks, size, pCount, pItems);
    });
    EXPECT_CALL(capped, GetILToNativeMapping3(_, _, _, _)).WillRepeatedly([](UINT_PTR, ULONG32 size, ULONG32* pCount, COR_DEBUG_IL_TO_NATIVE_MAP* pItems) {
        return Fill(RuntimeMap, size, pCount, pItems);
    });

    NativeToILMap map(&capped, oneFunction * 3);
    for (FunctionID function = 1; function <= 20; ++function)
    {
        EXPECT_EQ(map.GetILOffset(function, Module, HotStart + 0x10, false, ModuleUnloads::Snapshot(Unloads)), 0x02u);
        EXPECT_LE(map.GetMemorySize() - sizeof(NativeToILMap), oneFunction * 3 + 64 * sizeof(void*));
    }
}

TEST(NativeToILMapTest, GetILOffset_WithoutInfo9UsesTheCurrentCodeVersion)
{
    MockProfilerInfo profiler;
    profiler.supportsInfo9 = false;

    EXPECT_CALL(profiler, GetFunctionFromIP2(_, _, _)).WillOnce([](LPCBYTE, FunctionID* pFunctionId, ReJITID* pReJitId) {
        *pFunctionId = Function;
        *pReJitId = 0;
        return S_OK;
    });
    EXPECT_CALL(profiler, GetCodeInfo3(Function, 0, _, _, _))
        .Times(2)
        .WillRepeatedly([](FunctionID, ReJITID, ULONG32 size, ULONG32* pCount, COR_PRF_CODE_INFO* pItems) {
            return Fill(Blocks, size, pCount, pItems);
        });
    EXPECT_CALL(profiler, GetILToNativeMapping2(Function, 0, _, _, _))
        .Times(2)
        .WillRepeatedly([](FunctionID, ReJITID, ULONG32 size, ULONG32* pCount, COR_DEBUG_IL_TO_NATIVE_MAP* pItems) {
            return Fill(RuntimeMap, size, pCount, pItems);
        });

    NativeToILMap map(&profiler);
    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x30, false, ModuleUnloads::Snapshot(Unloads)), 0x08u);
    EXPECT_EQ(map.GetILOffset(Function, Module, ColdStart + 0x08, false, ModuleUnloads::Snapshot(Unloads)), 0x10u);
}

TEST(NativeToILMapTest, GetILOffset_WithoutProfilerInfoHasNoILOffset)
{
    NativeToILMap map(nullptr);

    EXPECT_FALSE(map.GetILOffset(Function, Module, HotStart, false, ModuleUnloads::Snapshot(Unloads)).has_value());
}

TEST(NativeToILMapTest, GetILOffset_RepeatedScansAboveTheCapKeepTheCachedFunctions)
{
    constexpr FunctionID FunctionCount = 150;
    FakeRuntime runtime(true);
    AddFunctions(runtime, 1, FunctionCount);
    NativeToILMap map(&runtime, SizeOfOneFunction() * 100);

    const auto firstScan = Scan(map, runtime, 1, FunctionCount);
    const auto secondScan = Scan(map, runtime, 1, FunctionCount);
    const auto thirdScan = Scan(map, runtime, 1, FunctionCount);

    // Only the functions that do not fit are loaded again.
    EXPECT_GT(secondScan, 0);
    EXPECT_LE(secondScan, firstScan / 3);
    EXPECT_EQ(thirdScan, secondScan);
}

TEST(NativeToILMapTest, GetILOffset_FunctionsNoLongerUsedMakeRoomForNewOnes)
{
    FakeRuntime runtime(true);
    AddFunctions(runtime, 1, 300);
    NativeToILMap map(&runtime, SizeOfOneFunction() * 100);

    Scan(map, runtime, 1, 200);
    for (int i = 0; i < 5; ++i)
    {
        Scan(map, runtime, 201, 300);
    }

    EXPECT_EQ(Scan(map, runtime, 201, 300), 0);
}

class NativeToILMapReJitTest : public TestWithParam<bool>
{
};

TEST_P(NativeToILMapReJitTest, GetILOffset_AlternatingSamplesFromOriginalAndRecompiledCode)
{
    FakeRuntime runtime(GetParam());
    runtime.Versions[0x1000] = {Function, 0, 10};
    runtime.Versions[0x5000] = {Function, 1, 70};
    NativeToILMap map(&runtime);

    EXPECT_EQ(map.GetILOffset(Function, Module, 0x5010, false, ModuleUnloads::Snapshot(Unloads)), 70u);
    EXPECT_EQ(map.GetILOffset(Function, Module, 0x1010, false, ModuleUnloads::Snapshot(Unloads)), 10u);
    const auto calls = runtime.Calls;
    for (int i = 0; i < 10; ++i)
    {
        EXPECT_EQ(map.GetILOffset(Function, Module, 0x5010, false, ModuleUnloads::Snapshot(Unloads)), 70u);
        EXPECT_EQ(map.GetILOffset(Function, Module, 0x1010, false, ModuleUnloads::Snapshot(Unloads)), 10u);
    }
    EXPECT_EQ(runtime.Calls, calls);
}

INSTANTIATE_TEST_SUITE_P(WithAndWithoutInfo9, NativeToILMapReJitTest, Bool());

TEST(NativeToILMapTest, GetILOffset_ModuleUnloadedDuringTheLookupIsNotCached)
{
    FakeRuntime runtime(true);
    runtime.Versions[0x1000] = {Function, 0, 10};
    NativeToILMap map(&runtime);

    // The module goes away while its map is read, then its IDs and addresses are reused.
    runtime.OnMapRead = [&] {
        runtime.OnMapRead = nullptr;
        Unloads.Add(Module);
        map.RemoveModule(Module);
        runtime.Versions[0x1000] = {Function, 0, 40};
    };

    EXPECT_FALSE(map.GetILOffset(Function, Module, 0x1010, false, ModuleUnloads::Snapshot(Unloads)).has_value());
    EXPECT_EQ(map.GetILOffset(Function, Module, 0x1010, false, ModuleUnloads::Snapshot(Unloads)), 40u);
}

TEST(NativeToILMapTest, GetILOffset_ModuleUnloadedBeforeTheMapIsReadIsNotCached)
{
    FakeRuntime runtime(true);
    runtime.Versions[0x1000] = {Function, 0, 10};
    NativeToILMap map(&runtime);

    const ModuleUnloads::Snapshot snapshot(Unloads);
    Unloads.Add(Module);
    map.RemoveModule(Module);
    EXPECT_FALSE(map.GetILOffset(Function, Module, 0x1010, false, snapshot).has_value());

    runtime.Versions[0x1000] = {Function, 0, 40};
    EXPECT_EQ(map.GetILOffset(Function, Module, 0x1010, false, ModuleUnloads::Snapshot(Unloads)), 40u);
}

TEST(NativeToILMapTest, GetILOffset_AnotherModuleUnloadedDuringTheLookupChangesNothing)
{
    FakeRuntime runtime(true);
    runtime.Versions[0x1000] = {Function, 0, 10};
    NativeToILMap map(&runtime);
    runtime.OnMapRead = [&] {
        Unloads.Add(OtherModule);
        map.RemoveModule(OtherModule);
    };

    EXPECT_EQ(map.GetILOffset(Function, Module, 0x1010, false, ModuleUnloads::Snapshot(Unloads)), 10u);
    const auto calls = runtime.Calls;
    EXPECT_EQ(map.GetILOffset(Function, Module, 0x1010, false, ModuleUnloads::Snapshot(Unloads)), 10u);
    EXPECT_EQ(runtime.Calls, calls);
}
