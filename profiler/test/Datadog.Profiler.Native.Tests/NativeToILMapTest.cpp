#include "gtest/gtest.h"
#include "gmock/gmock.h"

#include "NativeToILMap.h"
#include "MockProfilerInfo.h"

#include <algorithm>
#include <vector>

using namespace testing;

namespace {

constexpr ULONG32 NoMapping = 0xFFFFFFFF;
constexpr ULONG32 Prolog = 0xFFFFFFFE;
constexpr ULONG32 Epilog = 0xFFFFFFFD;

constexpr FunctionID Function = 0xF1;
constexpr ModuleID Module = 0xA1;
constexpr ModuleID OtherModule = 0xA2;

// Hot block at 0x1000 (0x40 bytes), cold block at 0x5000 (0x20 bytes).
constexpr UINT_PTR HotStart = 0x1000;
constexpr UINT_PTR ColdStart = 0x5000;

const std::vector<COR_PRF_CODE_INFO> Blocks{{HotStart, 0x40}, {ColdStart, 0x20}};

// Cold block offsets continue after the hot block: native 0x48 is ColdStart + 0x08.
const std::vector<COR_DEBUG_IL_TO_NATIVE_MAP> RuntimeMap{
    {Prolog, 0x00, 0x10},
    {0x02, 0x10, 0x30},
    {NoMapping, 0x2c, 0x30},
    {0x08, 0x30, 0x40},
    {0x10, 0x48, 0x58},
    {Epilog, 0x58, 0x60},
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

TEST(NativeToILMapTest, FromRuntimeMap_DropsUnmappedAndEpilogAndMapsPrologToZero)
{
    std::vector<COR_DEBUG_IL_TO_NATIVE_MAP> unsorted{
        {0x08, 0x30, 0x40},
        {Epilog, 0x58, 0x60},
        {Prolog, 0x00, 0x10},
        {NoMapping, 0x2c, 0x30},
        {0x02, 0x10, 0x30},
    };

    auto entries = NativeToILMap::FromRuntimeMap(unsorted.data(), unsorted.size());

    ASSERT_EQ(entries.size(), 3);
    EXPECT_EQ(entries[0].NativeOffset, 0x00u);
    EXPECT_EQ(entries[0].ILOffset, 0x00u);
    EXPECT_EQ(entries[1].NativeOffset, 0x10u);
    EXPECT_EQ(entries[1].ILOffset, 0x02u);
    EXPECT_EQ(entries[2].NativeOffset, 0x30u);
    EXPECT_EQ(entries[2].ILOffset, 0x08u);
}

TEST(NativeToILMapTest, GetILOffset_MapsHotAndColdBlocksOfACodeVersion)
{
    MockProfilerInfo profiler;
    ExpectInfo9Runtime(profiler, 1);
    NativeToILMap map(&profiler);

    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x04, false), 0x00u);
    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x10, false), 0x02u);
    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x20, false), 0x02u);
    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x30, false), 0x08u);
    // native offset 0x48 lives in the cold block
    EXPECT_EQ(map.GetILOffset(Function, Module, ColdStart + 0x08, false), 0x10u);
    // the epilog is attributed to the statement before it
    EXPECT_EQ(map.GetILOffset(Function, Module, ColdStart + 0x18, false), 0x10u);
}

TEST(NativeToILMapTest, GetILOffset_ReturnAddressLooksUpTheCallInstruction)
{
    MockProfilerInfo profiler;
    ExpectInfo9Runtime(profiler, 1);
    NativeToILMap map(&profiler);

    // A call ending at native 0x2f returns to 0x30, the first byte of the next statement.
    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x30, true), 0x02u);
    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x30, false), 0x08u);
}

TEST(NativeToILMapTest, GetILOffset_QueriesTheRuntimeOncePerFunction)
{
    MockProfilerInfo profiler;
    ExpectInfo9Runtime(profiler, 1);
    NativeToILMap map(&profiler);

    for (int i = 0; i < 100; ++i)
    {
        EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x10, false), 0x02u);
    }
}

TEST(NativeToILMapTest, GetILOffset_IpOutsideKnownVersionsIsNotReloadedOnEverySample)
{
    MockProfilerInfo profiler;
    ExpectInfo9Runtime(profiler, 1);
    NativeToILMap map(&profiler);

    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x10, false), 0x02u);
    for (int i = 0; i < 100; ++i)
    {
        EXPECT_FALSE(map.GetILOffset(Function, Module, 0x9000, false).has_value());
    }
}

TEST(NativeToILMapTest, RemoveModule_DropsItsMapsAndFreesMemory)
{
    MockProfilerInfo profiler;
    ExpectInfo9Runtime(profiler, 2);
    NativeToILMap map(&profiler);

    auto emptySize = map.GetMemorySize();
    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x10, false), 0x02u);
    auto filledSize = map.GetMemorySize();
    EXPECT_GT(filledSize, emptySize);

    map.RemoveModule(OtherModule);
    EXPECT_EQ(map.GetMemorySize(), filledSize);

    map.RemoveModule(Module);
    EXPECT_LT(map.GetMemorySize(), filledSize);

    // reloaded from the runtime after the module was removed
    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x10, false), 0x02u);
}

TEST(NativeToILMapTest, GetILOffset_StaysUnderTheMemoryCap)
{
    MockProfilerInfo profiler;
    ExpectInfo9Runtime(profiler, 1);
    NativeToILMap uncapped(&profiler);
    EXPECT_EQ(uncapped.GetILOffset(Function, Module, HotStart + 0x10, false), 0x02u);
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
        EXPECT_EQ(map.GetILOffset(function, Module, HotStart + 0x10, false), 0x02u);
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
    EXPECT_CALL(profiler, GetCodeInfo2(Function, _, _, _))
        .Times(2)
        .WillRepeatedly([](FunctionID, ULONG32 size, ULONG32* pCount, COR_PRF_CODE_INFO* pItems) {
            return Fill(Blocks, size, pCount, pItems);
        });
    EXPECT_CALL(profiler, GetILToNativeMapping2(Function, 0, _, _, _))
        .Times(2)
        .WillRepeatedly([](FunctionID, ReJITID, ULONG32 size, ULONG32* pCount, COR_DEBUG_IL_TO_NATIVE_MAP* pItems) {
            return Fill(RuntimeMap, size, pCount, pItems);
        });

    NativeToILMap map(&profiler);
    EXPECT_EQ(map.GetILOffset(Function, Module, HotStart + 0x30, false), 0x08u);
    EXPECT_EQ(map.GetILOffset(Function, Module, ColdStart + 0x08, false), 0x10u);
}

TEST(NativeToILMapTest, GetILOffset_WithoutProfilerInfoHasNoILOffset)
{
    NativeToILMap map(nullptr);

    EXPECT_FALSE(map.GetILOffset(Function, Module, HotStart, false).has_value());
}
