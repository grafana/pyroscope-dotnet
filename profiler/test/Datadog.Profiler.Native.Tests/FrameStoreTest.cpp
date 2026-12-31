// Unless explicitly stated otherwise all files in this repository are licensed under the Apache 2 License.
// This product includes software developed at Datadog (https://www.datadoghq.com/). Copyright 2022 Datadog, Inc.

#include "gtest/gtest.h"
#include "gmock/gmock.h"

#include "CoreLibMockProfilerInfo.h"
#include "FrameStore.h"
#include "ManagedCodeCache.h"
#include "MetricsRegistry.h"
#include "MockMetaDataImport.h"
#include "MockProfilerInfo.h"

#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>

using namespace testing;

namespace {

// Kept in sync with the plain placeholder produced by FrameStore::GetFrame. Although
// unresolved native frames are normally filtered out, Windows SEH recovery paths keep
// this frame, so it must remain suitable for direct use by the pprof sink.
constexpr const char* NotResolvedFrameText = "NotResolvedFrame";

} // namespace

// ============================================================================
// Fake-IP frame tests (pyroscope fork)
//
// The pyroscope fork resolves synthetic fake-IP frames to plain, human-readable
// names instead of Datadog's pipe-delimited "|lm:...|fn:...|sg:(?)" encoding,
// because the pprof sink consumes the frame name directly.
//
// FrameStore can be constructed with nullptr arguments here: the fake IP path
// (instructionPointer <= MaxFakeIP) returns immediately without touching any CLR APIs.
// ============================================================================
class FrameStoreTest : public ::testing::Test
{
protected:
    FrameStore frameStore{nullptr, nullptr, nullptr, nullptr};
};

TEST_F(FrameStoreTest, NullClassIdDoesNotQueryProfilerInfo)
{
    std::string typeName = "stale";

    EXPECT_FALSE(frameStore.GetTypeName(0, typeName));
    EXPECT_TRUE(typeName.empty());
}

TEST_F(FrameStoreTest, LockContentionFrameIsHumanReadable)
{
    auto [isManaged, frame] = frameStore.GetFrame(FrameStore::FakeLockContentionIP);
    EXPECT_TRUE(isManaged);
    EXPECT_EQ(frame.Frame, "lock-contention");
}

TEST_F(FrameStoreTest, AllocationFrameIsHumanReadable)
{
    auto [isManaged, frame] = frameStore.GetFrame(FrameStore::FakeAllocationIP);
    EXPECT_TRUE(isManaged);
    EXPECT_EQ(frame.Frame, "allocation");
}

TEST_F(FrameStoreTest, UnknownFakeFrameIsHumanReadable)
{
    auto [isManaged, frame] = frameStore.GetFrame(FrameStore::FakeUnknownIP);
    EXPECT_TRUE(isManaged);
    EXPECT_EQ(frame.Frame, "Unknown-Type.Unknown-Method");
}

TEST_F(FrameStoreTest, UnknownFrameTypeFrameIsHumanReadable)
{
    // Synthetic frame introduced in dd-trace-dotnet v3.44.0 (UnknownFrameTypeIP). Its
    // resolved flag depends on debug logging, so only assert the fork-simplified name.
    auto [isManaged, frame] = frameStore.GetFrame(FrameStore::UnknownFrameTypeIP);
    (void)isManaged;
    EXPECT_EQ(frame.Frame, "Unknown-Frame-Type");
}

TEST_F(FrameStoreTest, FakeFramesDoNotContainPipeDelimitedFormat)
{
    std::vector<uintptr_t> fakeIPs = {
        FrameStore::FakeUnknownIP,
        FrameStore::FakeLockContentionIP,
        FrameStore::FakeAllocationIP,
        FrameStore::UnknownFrameTypeIP
    };

    for (auto ip : fakeIPs)
    {
        auto [_, frame] = frameStore.GetFrame(ip);
        std::string frameStr(frame.Frame);
        EXPECT_EQ(frameStr.find("|lm:"), std::string::npos)
            << "Frame for IP " << ip << " should not contain |lm: but got: " << frameStr;
        EXPECT_EQ(frameStr.find("|fn:"), std::string::npos)
            << "Frame for IP " << ip << " should not contain |fn: but got: " << frameStr;
        EXPECT_EQ(frameStr.find("|ns:"), std::string::npos)
            << "Frame for IP " << ip << " should not contain |ns: but got: " << frameStr;
        EXPECT_EQ(frameStr.find("|ct:"), std::string::npos)
            << "Frame for IP " << ip << " should not contain |ct: but got: " << frameStr;
        EXPECT_EQ(frameStr.find("|sg:"), std::string::npos)
            << "Frame for IP " << ip << " should not contain |sg: but got: " << frameStr;
    }
}

// --- FormatFrame tests ---
// Test the static frame formatting function with various combinations
// of namespace, type, generics, and method names.

TEST(FormatFrameTest, SimpleNamespaceTypeMethod)
{
    auto result = FrameStore::FormatFrame(
        "System.Collections.Generic", "List", "", "Add", "");
    EXPECT_EQ(result, "System.Collections.Generic!List.Add");
}

TEST(FormatFrameTest, WithClassGenerics)
{
    auto result = FrameStore::FormatFrame(
        "System.Collections.Generic", "List", "<System.String>", "Add", "");
    EXPECT_EQ(result, "System.Collections.Generic!List<System.String>.Add");
}

TEST(FormatFrameTest, WithMethodGenerics)
{
    auto result = FrameStore::FormatFrame(
        "System.Linq", "Enumerable", "", "Select", "<System.Int32>");
    EXPECT_EQ(result, "System.Linq!Enumerable.Select<System.Int32>");
}

TEST(FormatFrameTest, WithBothClassAndMethodGenerics)
{
    auto result = FrameStore::FormatFrame(
        "System.Collections.Generic", "Dictionary", "<System.String, System.Int32>",
        "TryGetValue", "<System.Object>");
    EXPECT_EQ(result, "System.Collections.Generic!Dictionary<System.String, System.Int32>.TryGetValue<System.Object>");
}

TEST(FormatFrameTest, EmptyNamespace)
{
    auto result = FrameStore::FormatFrame(
        "", "MyType", "", "DoWork", "");
    EXPECT_EQ(result, "MyType.DoWork");
}

TEST(FormatFrameTest, MultipleClassGenericParameters)
{
    auto result = FrameStore::FormatFrame(
        "System.Collections.Generic", "Dictionary", "<System.String, System.Int32>",
        "ContainsKey", "");
    EXPECT_EQ(result, "System.Collections.Generic!Dictionary<System.String, System.Int32>.ContainsKey");
}

TEST(FormatFrameTest, NestedNamespace)
{
    auto result = FrameStore::FormatFrame(
        "MyApp.Services.Internal", "OrderService", "", "FindNearestVehicle", "");
    EXPECT_EQ(result, "MyApp.Services.Internal!OrderService.FindNearestVehicle");
}

TEST(FormatFrameTest, UnknownTypeWithMethodGenerics)
{
    auto result = FrameStore::FormatFrame(
        "", "Unknown-Type", "", "SomeMethod", "<T0>");
    EXPECT_EQ(result, "Unknown-Type.SomeMethod<T0>");
}

TEST(FormatFrameTest, DoesNotContainPipeDelimitedMarkers)
{
    auto result = FrameStore::FormatFrame(
        "System.Threading", "Monitor", "", "Enter", "");
    EXPECT_EQ(result, "System.Threading!Monitor.Enter");
    EXPECT_EQ(result.find("|lm:"), std::string::npos);
    EXPECT_EQ(result.find("|ns:"), std::string::npos);
    EXPECT_EQ(result.find("|ct:"), std::string::npos);
    EXPECT_EQ(result.find("|fn:"), std::string::npos);
    EXPECT_EQ(result.find("|sg:"), std::string::npos);
}

// ============================================================================
// Native-IP resolution tests (carried over from dd-trace-dotnet v3.44.0)
//
// These guard the contract that FrameStore::GetFrame uses to tell
// RawSampleTransformer whether a frame is resolved (kept) or not (dropped):
//   - pair<true, ...>  => keep the frame in the sample
//   - pair<false, ...> => drop the frame from the sample
//
// Native instruction pointers (addresses that don't belong to any managed method)
// MUST be reported as "not resolved" (false) so that they are filtered out by the
// transformer. Regressing this behavior causes long runs of "NotResolvedFrame"
// entries at the top of exception/walltime profiles on platforms that unwind
// native frames before reaching managed frames (notably Linux ARM64, where the
// HybridUnwinder walks native frames via libunwind before transitioning to
// managed frames via frame-pointer unwinding).
//
// Two parallel code paths exist in FrameStore::GetFrame:
//   * no ManagedCodeCache: asks ICorProfilerInfo::GetFunctionFromIP directly
//   * with ManagedCodeCache: asks the cache for the FunctionID
// Both must behave the same way for native IPs.
//
// These use a distinct test suite name (FrameStoreNativeIpTest) so they can be
// declared with plain TEST(...) alongside the TEST_F fixture above; GoogleTest
// forbids mixing TEST and TEST_F within the same suite.
// ============================================================================

// No-cache path: a native IP (FAILED hr from GetFunctionFromIP) must be reported as
// not resolved so RawSampleTransformer drops it from the sample.
TEST(FrameStoreNativeIpTest, GetFrame_NoCache_NativeIp_ReturnsNotResolvedAndDropped)
{
    auto mockProfiler = MockProfilerInfo{};

    EXPECT_CALL(mockProfiler, GetFunctionFromIP(_, _))
        .WillRepeatedly(Return(E_FAIL));

    FrameStore frameStore(
        /*pCorProfilerInfo*/ &mockProfiler,
        /*pConfiguration  */ nullptr,
        /*pDebugInfoStore */ nullptr,
        /*pManagedCodeCache*/ nullptr);

    // IP must be greater than FrameStore::MaxFakeIP so we don't hit the fake-IP
    // short-circuit at the top of GetFrame.
    const uintptr_t nativeIp = 0x12345;

    auto [isResolved, frameInfo] = frameStore.GetFrame(nativeIp);

    EXPECT_FALSE(isResolved) << "Native IPs must be reported as unresolved so "
                                "RawSampleTransformer drops them from the sample.";
    EXPECT_EQ(std::string(frameInfo.Frame), std::string(NotResolvedFrameText));
}

// Cached path: a native IP that is not in any managed code range must be reported as
// not resolved. The ManagedCodeCache returns InvalidFunctionId for such IPs;
// FrameStore must translate that to isResolved == false.
//
// This is the regression guard for the ARM64 exception-profiling issue where a
// long sequence of "NotResolvedFrame" entries leaked into the sample because
// FrameStore was returning isResolved == true for InvalidFunctionId.
TEST(FrameStoreNativeIpTest, GetFrame_WithCache_NativeIp_ReturnsNotResolvedAndDropped)
{
    auto mockProfiler = MockProfilerInfo{};

    // Empty cache => any IP resolves to InvalidFunctionId (there are no registered
    // JIT ranges and no R2R modules), which is exactly the "native IP" case.
    MetricsRegistry metricsRegistry;
    auto cache = std::make_unique<ManagedCodeCache>(&mockProfiler, metricsRegistry);
    cache->Initialize();

    FrameStore frameStore(
        /*pCorProfilerInfo*/ &mockProfiler,
        /*pConfiguration  */ nullptr,
        /*pDebugInfoStore */ nullptr,
        /*pManagedCodeCache*/ cache.get());

    // Sanity-check the upstream contract we rely on: the cache must report the IP
    // as "definitely native" (a value equal to InvalidFunctionId), not nullopt.
    const uintptr_t nativeIp = 0xDEAD;
    auto cacheResult = cache->GetFunctionInfo(nativeIp);
    ASSERT_TRUE(cacheResult.has_value());
    ASSERT_EQ(ManagedCodeCache::InvalidFunctionId, cacheResult->FunctionId);

    auto [isResolved, frameInfo] = frameStore.GetFrame(nativeIp);

    EXPECT_FALSE(isResolved) << "Native IPs (InvalidFunctionId from the cache) must "
                                "be reported as unresolved so RawSampleTransformer "
                                "drops them from the sample.";
    EXPECT_EQ(std::string(frameInfo.Frame), std::string(NotResolvedFrameText));

    cache.reset();
}

// Test: an IP resolving to a dynamic method must be dropped (isResolved=false) instead
// of being resolved into the misleading Unknown-Method placeholder: such methods have no
// metadata token, so their name could never be resolved anyway.
// NOTE (pyroscope fork): kept in the FrameStoreNativeIpTest suite (upstream declares it
// under FrameStoreTest) because the fork uses TEST_F(FrameStoreTest, ...) fixtures and
// GoogleTest forbids mixing TEST and TEST_F within the same suite.
TEST(FrameStoreNativeIpTest, GetFrame_WithCache_DynamicMethod_ReturnsNotResolvedAndDropped)
{
    auto mockProfiler = MockProfilerInfo{};

    const FunctionID dynamicFuncId = 0xD1;
    const uintptr_t codeStart = 0x20000;
    const ULONG32 codeSize = 0x100;

    EXPECT_CALL(mockProfiler, GetCodeInfo2(dynamicFuncId, _, _, _))
        .WillOnce([codeStart, codeSize](FunctionID, ULONG32, ULONG32* pcCodeInfos,
                                         COR_PRF_CODE_INFO codeInfos[]) {
            if (pcCodeInfos != nullptr) *pcCodeInfos = 1;
            if (codeInfos != nullptr)
            {
                codeInfos[0].startAddress = codeStart;
                codeInfos[0].size = codeSize;
            }
            return S_OK;
        });

    MetricsRegistry metricsRegistry;
    auto cache = std::make_unique<ManagedCodeCache>(&mockProfiler, metricsRegistry);
    cache->Initialize();
    cache->AddFunction(dynamicFuncId, /*isDynamic*/ true, /*reJitId*/ 0);

    FrameStore frameStore(
        /*pCorProfilerInfo*/ &mockProfiler,
        /*pConfiguration  */ nullptr,
        /*pDebugInfoStore */ nullptr,
        /*pManagedCodeCache*/ cache.get());

    auto [isResolved, frameInfo] = frameStore.GetFrame(codeStart + 0x10);

    EXPECT_FALSE(isResolved) << "Dynamic-method frames must be dropped, not resolved "
                                 "into a placeholder that implies a resolution failure.";
    EXPECT_EQ(std::string(frameInfo.Frame), std::string(NotResolvedFrameText));

    cache.reset();
}

// NOTE (pyroscope fork): upstream's GetFrame_FakeIps_ShortCircuitToResolvedPlaceholders
// test is intentionally not carried here. The fork resolves synthetic fake-IP frames to
// plain human-readable names rather than Datadog's pipe-delimited encoding, and covers
// that behavior with the TEST_F(FrameStoreTest, ...) fixtures above
// (LockContentionFrameIsHumanReadable / AllocationFrameIsHumanReadable /
// UnknownFakeFrameIsHumanReadable / FakeFramesDoNotContainPipeDelimitedFormat).

#ifdef _WINDOWS
// Windows only: cached-path "nullopt" branch simulates the SEH mirror inside
// ManagedCodeCache::GetFunctionInfo. When ICorProfilerInfo::GetFunctionFromIP crashes
// (e.g. module unloaded concurrently) the __try/__except in the cache returns
// std::nullopt. FrameStore must translate that to {isResolved=true, NotResolvedFrame}
// so the Windows pipeline preserves the placeholder frame rather than dropping it.
//
// This guards the distinction between "cache returned nullopt" (SEH, keep the frame)
// and "cache returned InvalidFunctionId" (native, drop the frame).
TEST(FrameStoreNativeIpTest, GetFrame_WithCache_CachedPathNullopt_ReturnsResolvedPlaceholder)
{
    auto mockProfiler = MockProfilerInfo{};

    MetricsRegistry metricsRegistry;
    auto cache = std::make_unique<ManagedCodeCache>(&mockProfiler, metricsRegistry);
    cache->Initialize();

    // Register an R2R module range so GetFunctionInfo falls through to
    // GetFunctionFromIP_Original (which wraps the ICorProfilerInfo call in __try/__except).
    const uintptr_t r2rCodeStart = 0xC0000000;
    const uintptr_t r2rCodeEnd   = 0xC000FFFF;
    const uintptr_t ipInR2R      = r2rCodeStart + 0x500;

    std::vector<ModuleCodeRange> moduleRanges;
    moduleRanges.emplace_back(r2rCodeStart, r2rCodeEnd);
    cache->AddModuleRangesToCache(std::move(moduleRanges));

    // Simulate a crash during GetFunctionFromIP by raising an access violation.
    // Mirrors the real-world scenario where the CLR unloads the module containing
    // the target symbol while we resolve the IP.
    EXPECT_CALL(mockProfiler, GetFunctionFromIP(reinterpret_cast<LPCBYTE>(ipInR2R), _))
        .WillOnce([](LPCBYTE, FunctionID*) -> HRESULT {
            ::RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
            return S_OK; // unreachable
        });

    FrameStore frameStore(
        /*pCorProfilerInfo*/ &mockProfiler,
        /*pConfiguration  */ nullptr,
        /*pDebugInfoStore */ nullptr,
        /*pManagedCodeCache*/ cache.get());

    // Sanity-check the upstream contract: the cache reports nullopt (SEH path).
    ASSERT_FALSE(cache->GetFunctionInfo(ipInR2R).has_value());

    // Re-arm the mock for the GetFrame call.
    EXPECT_CALL(mockProfiler, GetFunctionFromIP(reinterpret_cast<LPCBYTE>(ipInR2R), _))
        .WillOnce([](LPCBYTE, FunctionID*) -> HRESULT {
            ::RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
            return S_OK;
        });

    auto [isResolved, frameInfo] = frameStore.GetFrame(ipInR2R);

    EXPECT_TRUE(isResolved) << "When the cache signals SEH (nullopt), FrameStore must "
                               "keep the frame (isResolved=true) to preserve the "
                               "legacy Windows placeholder behavior.";
    EXPECT_EQ(std::string(frameInfo.Frame), std::string(NotResolvedFrameText));

    cache.reset();
}
#endif

// ============================================================================
// Module unload: IDs and addresses can be reused by the next module.
// ============================================================================
namespace {

// Runtime with a single method, which can be replaced by one of another module.
class SingleMethodProfilerInfo : public testing::NiceMock<CoreLibMockProfilerInfo>
{
public:
    HRESULT STDMETHODCALLTYPE GetFunctionInfo2(
        FunctionID, COR_PRF_FRAME_INFO, ClassID* pClassId, ModuleID* pModuleId, mdToken* pToken,
        ULONG32, ULONG32* pcTypeArgs, ClassID[]) override
    {
        ++FunctionInfoCount;
        *pClassId = 0xC1;
        *pModuleId = 0xA1;
        *pToken = 0x06000001;
        *pcTypeArgs = 0;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetModuleMetaData(ModuleID, DWORD, REFIID, IUnknown** ppOut) override
    {
        *ppOut = Metadata;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetClassIDInfo2(
        ClassID classId, ModuleID* pModuleId, mdTypeDef*, ClassID*,
        ULONG32 size, ULONG32* pcTypeArgs, ClassID typeArgs[]) override
    {
        if (pModuleId != nullptr)
        {
            *pModuleId = classId == 0xC2 ? 0xA2 : 0xA1;
        }
        if (pcTypeArgs != nullptr)
        {
            *pcTypeArgs = classId == 0xC1 && IsGeneric ? 1 : 0;
        }
        if (size != 0)
        {
            typeArgs[0] = 0xC2;
        }
        return S_OK;
    }

    MockMetaDataImport* Metadata = nullptr;
    bool IsGeneric = false;
    int FunctionInfoCount = 0;
};

// Like DebugInfoStore, only Get() loads the lines of a module.
class FakeDebugInfoStore : public IDebugInfoStore
{
public:
    SymbolDebugInfo Get(ModuleID moduleId, mdMethodDef, const ModuleUnloads::Snapshot& unloads) override
    {
        if (OnGet)
        {
            OnGet();
        }
        if (!unloads.IsUnloaded(moduleId))
        {
            _loadedModules.insert(moduleId);
        }
        return {"/src/Plugin.cs", 7, HasLines};
    }

    std::uint32_t GetLine(ModuleID moduleId, mdMethodDef, std::uint32_t ilOffset) override
    {
        return _loadedModules.count(moduleId) != 0 ? 9 + ilOffset : 0;
    }

    void RemoveModule(ModuleID moduleId) override
    {
        _loadedModules.erase(moduleId);
        RemovedModules.push_back(moduleId);
    }

    size_t GetMemorySize() const override { return 0; }
    void LogMemoryBreakdown() const override {}

    std::function<void()> OnGet;
    bool HasLines = true;
    std::vector<ModuleID> RemovedModules;

private:
    std::set<ModuleID> _loadedModules;
};

} // namespace

class FrameStoreUnloadTest : public ::testing::Test
{
protected:
    static constexpr ModuleID Module = 0xA1;
    static constexpr FunctionID Function = 0xF1;
    static constexpr uintptr_t Ip = 0x10010;

    void SetUp() override
    {
        profiler.AddModule(Module, WStr("Plugin"));
        profiler.Metadata = &first;
        ON_CALL(profiler, GetFunctionFromIP).WillByDefault([](LPCBYTE, FunctionID* pFunctionId) {
            *pFunctionId = Function;
            return S_OK;
        });
        ON_CALL(profiler, GetFunctionFromIP2).WillByDefault([](LPCBYTE, FunctionID* pFunctionId, ReJITID* pReJitId) {
            *pFunctionId = Function;
            *pReJitId = 0;
            return S_OK;
        });
        auto oneBlock = [](ULONG32* pCount, COR_PRF_CODE_INFO* pItems) {
            *pCount = 1;
            if (pItems != nullptr)
            {
                pItems[0] = {0x10000, 0x40};
            }
            return S_OK;
        };
        ON_CALL(profiler, GetCodeInfo2).WillByDefault([oneBlock](FunctionID, ULONG32, ULONG32* pCount, COR_PRF_CODE_INFO* pItems) {
            return oneBlock(pCount, pItems);
        });
        ON_CALL(profiler, GetCodeInfo3).WillByDefault([oneBlock](FunctionID, ReJITID, ULONG32, ULONG32* pCount, COR_PRF_CODE_INFO* pItems) {
            return oneBlock(pCount, pItems);
        });
        ON_CALL(profiler, GetILToNativeMapping2).WillByDefault([this](FunctionID, ReJITID, ULONG32, ULONG32* pCount, COR_DEBUG_IL_TO_NATIVE_MAP* pItems) {
            *pCount = 1;
            if (pItems != nullptr)
            {
                pItems[0] = {ilOffset, 0, 0};
            }
            return S_OK;
        });
    }

    MockMetaDataImport first{WStr("Plugins.First"), WStr("Run")};
    MockMetaDataImport second{WStr("Plugins.Second"), WStr("Run")};
    SingleMethodProfilerInfo profiler;
    FakeDebugInfoStore debugInfoStore;
    ULONG32 ilOffset = 0;
};

TEST_F(FrameStoreUnloadTest, RemoveModule_ReusedFunctionIdIsResolvedAgainAndOldViewsStayValid)
{
    FrameStore frameStore(&profiler, nullptr, &debugInfoStore, nullptr);
    auto [_, oldFrame] = frameStore.GetFrame(Ip);
    EXPECT_EQ(oldFrame.Frame, "Plugins!First.Run");
    EXPECT_EQ(oldFrame.Line, 9u);

    frameStore.RemoveModule(Module);
    EXPECT_THAT(debugInfoStore.RemovedModules, ElementsAre(Module));
    profiler.Metadata = &second;

    EXPECT_EQ(frameStore.GetFrame(Ip).second.Frame, "Plugins!Second.Run");
    EXPECT_EQ(oldFrame.Frame, "Plugins!First.Run");
    EXPECT_EQ(oldFrame.ModuleName, "Plugin");
}

TEST_F(FrameStoreUnloadTest, RemoveModule_OtherModulesStayCached)
{
    FrameStore frameStore(&profiler, nullptr, &debugInfoStore, nullptr);
    frameStore.GetFrame(Ip);

    frameStore.RemoveModule(Module + 1);
    frameStore.GetFrame(Ip);

    EXPECT_EQ(profiler.FunctionInfoCount, 1);
}

TEST_F(FrameStoreUnloadTest, GetFrame_AnotherModuleUnloadedDuringTheLookupKeepsTheLines)
{
    FrameStore frameStore(&profiler, nullptr, &debugInfoStore, nullptr);
    EXPECT_EQ(frameStore.GetFrame(Ip).second.Line, 9u);

    EXPECT_CALL(profiler, GetFunctionFromIP)
        .WillOnce([&](LPCBYTE, FunctionID* pFunctionId) {
            frameStore.RemoveModule(Module + 1);
            *pFunctionId = Function;
            return S_OK;
        })
        .WillRepeatedly([](LPCBYTE, FunctionID* pFunctionId) {
            *pFunctionId = Function;
            return S_OK;
        });
    EXPECT_EQ(frameStore.GetFrame(Ip).second.Line, 9u);
    EXPECT_EQ(frameStore.GetFrame(Ip).second.Line, 9u);
    EXPECT_EQ(profiler.FunctionInfoCount, 1);
}

TEST_F(FrameStoreUnloadTest, GetFrame_MethodResolvedDuringAnUnrelatedUnloadIsCachedWithItsLines)
{
    FrameStore frameStore(&profiler, nullptr, &debugInfoStore, nullptr);
    debugInfoStore.OnGet = [&] { frameStore.RemoveModule(Module + 1); };

    EXPECT_EQ(frameStore.GetFrame(Ip).second.Line, 9u);
    EXPECT_EQ(frameStore.GetFrame(Ip).second.Line, 9u);
    EXPECT_EQ(profiler.FunctionInfoCount, 1);
}

TEST_F(FrameStoreUnloadTest, GetFrame_MoreUnloadsThanRememberedDoNotLoseLines)
{
    FrameStore frameStore(&profiler, nullptr, &debugInfoStore, nullptr);
    debugInfoStore.OnGet = [&] {
        debugInfoStore.OnGet = nullptr;
        for (std::size_t i = 0; i <= ModuleUnloads::Capacity; ++i)
        {
            frameStore.RemoveModule(Module + 1);
        }
    };

    EXPECT_EQ(frameStore.GetFrame(Ip).second.Line, 0u);
    EXPECT_EQ(frameStore.GetFrame(Ip).second.Line, 9u);
}

TEST_F(FrameStoreUnloadTest, GetFrame_ModuleUnloadedDuringTheLookupIsNotCached)
{
    FrameStore frameStore(&profiler, nullptr, &debugInfoStore, nullptr);
    debugInfoStore.OnGet = [&] {
        debugInfoStore.OnGet = nullptr;
        frameStore.RemoveModule(Module);
        profiler.Metadata = &second;
    };

    auto [_, oldFrame] = frameStore.GetFrame(Ip);
    EXPECT_EQ(oldFrame.Line, 0u);
    EXPECT_EQ(debugInfoStore.GetLine(Module, 0x06000001, 0), 0u);

    // The IL map must be the one of the new method too.
    ilOffset = 5;
    auto newFrame = frameStore.GetFrame(Ip).second;
    EXPECT_EQ(newFrame.Frame, "Plugins!Second.Run");
    EXPECT_EQ(newFrame.Line, 14u);
    EXPECT_EQ(oldFrame.Frame, "Plugins!First.Run");
}

TEST_F(FrameStoreUnloadTest, GetFrame_WithCache_RuntimeIsNotAskedAboutAnUnloadedFunction)
{
    MetricsRegistry metricsRegistry;
    ManagedCodeCache cache(&profiler, metricsRegistry);
    ASSERT_TRUE(cache.Initialize());
    cache.AddFunction(Function, /*isDynamic*/ false, /*reJitId*/ 0);
    FrameStore frameStore(&profiler, nullptr, &debugInfoStore, &cache);
    EXPECT_TRUE(frameStore.GetFrame(Ip).first);

    frameStore.RemoveModule(Module);
    // The code cache still knows the function but its code is gone.
    ASSERT_EQ(cache.GetFunctionInfo(Ip)->FunctionId, Function);
    ON_CALL(profiler, GetFunctionFromIP).WillByDefault(Return(E_FAIL));

    EXPECT_FALSE(frameStore.GetFrame(Ip).first);
    EXPECT_EQ(profiler.FunctionInfoCount, 1);
}

TEST_F(FrameStoreUnloadTest, GetFrame_RuntimeIsNotAskedForTheLinesOfCollectibleCode)
{
    ON_CALL(profiler, GetModuleInfo2).WillByDefault([&](ModuleID moduleId, LPCBYTE*, ULONG, ULONG*, WCHAR*, AssemblyID*, DWORD* pFlags) {
        *pFlags = moduleId == Module ? COR_PRF_MODULE_DISK : COR_PRF_MODULE_COLLECTIBLE;
        return S_OK;
    });
    EXPECT_CALL(profiler, GetCodeInfo3).Times(0);
    EXPECT_CALL(profiler, GetILToNativeMapping2).Times(0);

    // Like DebugInfoStore for a collectible module
    debugInfoStore.HasLines = false;
    EXPECT_EQ(FrameStore(&profiler, nullptr, &debugInfoStore, nullptr).GetFrame(Ip).second.Line, 0u);

    // Generic type of a regular module, with a type argument from a collectible one
    debugInfoStore.HasLines = true;
    profiler.IsGeneric = true;
    FrameStore frameStore(&profiler, nullptr, &debugInfoStore, nullptr);
    auto frame = frameStore.GetFrame(Ip).second;
    EXPECT_EQ(frame.Filename, "/src/Plugin.cs");
    EXPECT_EQ(frame.StartLine, 7u);
    EXPECT_EQ(frame.Line, 0u);
}
