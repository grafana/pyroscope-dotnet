// Unless explicitly stated otherwise all files in this repository are licensed under the Apache 2 License.
// This product includes software developed at Datadog (https://www.datadoghq.com/). Copyright 2022 Datadog, Inc.

#include "gtest/gtest.h"

#include <chrono>
#include <cstring>
#include <fstream>
#include <future>
#include <span>
#include <vector>

#include "DebugInfoStore.h"

#define GUID_DEFINED
#define MDTOKEN_DEFINED
#include "shared/src/native-lib/PPDB/inc/PPDBReader.hpp"
#undef MDTOKEN_DEFINED
#undef GUID_DEFINED
#include "MockProfilerInfo.h"
#include "ProfilerMockedInterface.h"
#include "SamplePdb.h"

#include "shared/src/native-src/dd_filesystem.hpp"
#include "shared/src/native-src/string.h"

#ifdef _WINDOWS
#include "..\Datadog.Profiler.Native.Windows\SymPdbParser.h"
#include "..\Datadog.Profiler.Native.Windows\DbgHelpParser.h"
#include <metahost.h>
#include <atlbase.h>
#endif

using ::testing::Return;
using ::testing::ReturnRef;

namespace
{
    // Helper function to get the current process executable path (cross-platform)
    bool GetCurrentProcessPath(std::string& outPath)
    {
#ifdef _WINDOWS
        char buffer[MAX_PATH];
        DWORD len = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
        if (len == 0 || len == MAX_PATH)
        {
            return false;
        }
        outPath = std::string(buffer);
#else
        char buffer[PATH_MAX];
        ssize_t len = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
        if (len == -1)
        {
            return false;
        }
        buffer[len] = '\0';
        outPath = std::string(buffer);
#endif
        return true;
    }

    // Helper function to build path to a sample PDB based on process location
    // Returns a pair of (pdbPath, modulePath)
    std::pair<fs::path, fs::path> GetSamplePdbPath(const std::string& sampleName, const std::string& targetFramework)
    {
        std::string processPath;
        if (!GetCurrentProcessPath(processPath))
        {
            return {};
        }

        // Build path relative to the process location: ../../src/Demos/{sampleName}/{targetFramework}/{sampleName}.pdb
        fs::path pdbPath = fs::path(processPath).parent_path() / ".." / ".." / "src" / "Demos" / sampleName / targetFramework / (sampleName + ".pdb");

        // Module is in the same directory with .exe extension
        fs::path modulePath = pdbPath.parent_path() / (sampleName + ".exe");

        return {pdbPath, modulePath};
    }
} // anonymous namespace

#ifdef _WINDOWS

// This test validates that SymPdbParser can parse symbols from a .NET Framework PDB (Windows PDB format).
// .NET Framework (net48) produces Windows PDB files that cannot be parsed as Portable PDBs.
TEST(DebugInfoStoreTest, ParseModuleDebugInfo_SymPdbParser)
{
    // Get paths to the sample PDB and module
    auto [pdbPath, modulePath] = GetSamplePdbPath("Samples.Computer01", "net48");

    if (pdbPath.empty())
    {
        GTEST_SKIP() << "Failed to get current process path";
        return;
    }

    std::error_code ec;
    if (!fs::exists(pdbPath, ec) || !fs::exists(modulePath, ec))
    {
        GTEST_SKIP() << "Samples.Computer01.pdb (net48) not found. Build the Samples.Computer01 project for net48 first.";
        return;
    }

    // Create a minimal mock configuration
    auto [configuration, mockConfiguration] = CreateConfiguration();
    EXPECT_CALL(mockConfiguration, IsDebugInfoEnabled()).WillRepeatedly(Return(true));

    // Initialize COM
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool comInitialized = SUCCEEDED(hr);

    // Get IMetaDataImport from the module file for Windows PDB parsing
    CComPtr<ICLRMetaHost> pMetaHost;
    hr = CLRCreateInstance(CLSID_CLRMetaHost, IID_ICLRMetaHost, (void**)&pMetaHost);
    ASSERT_TRUE(SUCCEEDED(hr)) << "Failed to create CLRMetaHost";

    // Get .NET Framework 4.0 runtime for metadata access
    CComPtr<ICLRRuntimeInfo> pRuntimeInfo;
    hr = pMetaHost->GetRuntime(L"v4.0.30319", IID_ICLRRuntimeInfo, (void**)&pRuntimeInfo);
    ASSERT_TRUE(SUCCEEDED(hr)) << "Failed to get .NET Framework 4.0 runtime";

    CComPtr<IMetaDataDispenser> pMetaDataDispenser;
    hr = pRuntimeInfo->GetInterface(CLSID_CorMetaDataDispenser, IID_IMetaDataDispenser, (void**)&pMetaDataDispenser);
    ASSERT_TRUE(SUCCEEDED(hr)) << "Failed to get IMetaDataDispenser";

    // Convert module path to wide string
    int len = MultiByteToWideChar(CP_UTF8, 0, modulePath.string().c_str(), -1, nullptr, 0);
    std::wstring wModulePath(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, modulePath.string().c_str(), -1, &wModulePath[0], len);

    // Open the module to get metadata
    CComPtr<IMetaDataImport> pMetaDataImport;
    hr = pMetaDataDispenser->OpenScope(wModulePath.c_str(), ofRead, IID_IMetaDataImport, (IUnknown**)&pMetaDataImport);
    ASSERT_TRUE(SUCCEEDED(hr)) << "Failed to open module metadata";

    // Parse the PDB
    ModuleDebugInfo moduleInfo;
    SymParser parser;
    bool success = parser.LoadPdbFile(pMetaDataImport, &moduleInfo, pdbPath.string(), modulePath.string());

    // COM cleanup is automatic via CComPtr
    if (comInitialized)
    {
        CoUninitialize();
    }

    // Validate that symbols were loaded
    // For .NET Framework PDB (Windows PDB format), the LoadingState should be Windows
    ASSERT_EQ(moduleInfo.LoadingState, SymbolLoadingState::Windows)
        << "Expected Windows PDB format for .NET Framework compilation (net48)";

    // Validate that debug info was populated
    ASSERT_FALSE(moduleInfo.Files.empty()) << "Expected at least one source file in debug info";
    ASSERT_FALSE(moduleInfo.RidToDebugInfo.empty()) << "Expected RID to debug info mapping for Windows PDB";

    // The first entry should be the empty string placeholder
    ASSERT_EQ(moduleInfo.Files[0], DebugInfoStore::NoFileFound);

    // Validate that we have actual source files loaded
    ASSERT_GT(moduleInfo.Files.size(), 1) << "Expected more than just the placeholder entry";

    // At least one file should reference a .cs source file
    bool foundCsFile = false;
    for (const auto& file : moduleInfo.Files)
    {
        if (file.find(".cs") != std::string::npos)
        {
            foundCsFile = true;
            break;
        }
    }
    ASSERT_TRUE(foundCsFile) << "Expected at least one .cs source file in debug info";

    // Validate that we have RID mappings
    ASSERT_GT(moduleInfo.RidToDebugInfo.size(), 1) << "Expected RID to debug info mappings";

    // Validate that at least some entries have valid line numbers
    bool foundValidLineNumber = false;
    for (const auto& debugInfo : moduleInfo.RidToDebugInfo)
    {
        if (debugInfo.StartLine > 0 && debugInfo.File != DebugInfoStore::NoFileFound)
        {
            foundValidLineNumber = true;
            break;
        }
    }
    ASSERT_TRUE(foundValidLineNumber) << "Expected at least one RVA with valid line number and source file";
}

// This test validates that DbgHelpParser can parse symbols from a .NET Framework PDB (Windows PDB format).
// DbgHelpParser uses the Windows DbgHelp API and doesn't require IMetaDataImport.
TEST(DebugInfoStoreTest, ParseModuleDebugInfo_DbgHelp)
{
    // Get paths to the sample PDB and module
    auto [pdbPath, modulePath] = GetSamplePdbPath("Samples.Computer01", "net48");

    if (pdbPath.empty())
    {
        GTEST_SKIP() << "Failed to get current process path";
        return;
    }

    std::error_code ec;
    if (!fs::exists(pdbPath, ec) || !fs::exists(modulePath, ec))
    {
        GTEST_SKIP() << "Samples.Computer01.pdb (net48) not found. Build the Samples.Computer01 project for net48 first.";
        return;
    }

    // Parse the PDB using DbgHelpParser
    ModuleDebugInfo moduleInfo;
    DbgHelpParser parser;
    bool success = parser.LoadPdbFile(&moduleInfo, pdbPath.string());

    ASSERT_TRUE(success) << "Failed to load PDB file with DbgHelpParser";

    // Validate that symbols were loaded
    // For .NET Framework PDB (Windows PDB format), the LoadingState should be Windows
    ASSERT_EQ(moduleInfo.LoadingState, SymbolLoadingState::Windows)
        << "Expected Windows PDB format for .NET Framework compilation (net48)";

    // Validate that debug info was populated
    ASSERT_FALSE(moduleInfo.Files.empty()) << "Expected at least one source file in debug info";
    ASSERT_FALSE(moduleInfo.RidToDebugInfo.empty()) << "Expected RID to debug info mapping for Windows PDB";

    // The first entry should be the empty string placeholder
    ASSERT_EQ(moduleInfo.Files[0], DebugInfoStore::NoFileFound);

    // Validate that we have actual source files loaded
    ASSERT_GT(moduleInfo.Files.size(), 1) << "Expected more than just the placeholder entry";

    // At least one file should reference a .cs source file
    bool foundCsFile = false;
    for (const auto& file : moduleInfo.Files)
    {
        if (file.find(".cs") != std::string::npos)
        {
            foundCsFile = true;
            break;
        }
    }
    ASSERT_TRUE(foundCsFile) << "Expected at least one .cs source file in debug info";

    // Validate that we have RID mappings
    ASSERT_GT(moduleInfo.RidToDebugInfo.size(), 1) << "Expected RID to debug info mappings";

    // Validate that at least some entries have valid line numbers
    bool foundValidLineNumber = false;
    for (const auto& debugInfo : moduleInfo.RidToDebugInfo)
    {
        if (debugInfo.StartLine > 0 && debugInfo.File != DebugInfoStore::NoFileFound)
        {
            foundValidLineNumber = true;
            break;
        }
    }
    ASSERT_TRUE(foundValidLineNumber) << "Expected at least one RID with valid line number and source file";
}

#endif // _WINDOWS


// Additional test to verify that .NET Core/5+ PDBs are Portable format
TEST(DebugInfoStoreTest, ParseModuleDebugInfo_NetCorePortable)
{
    // Get paths to the sample PDB and module
    auto [pdbPath, modulePath] = GetSamplePdbPath("Samples.BuggyBits", "net11.0");
    if (pdbPath.empty())
    {
        GTEST_SKIP() << "Failed to get current process path";
        return;
    }

    std::error_code ec;
    if (!fs::exists(pdbPath, ec) || !fs::exists(modulePath, ec))
    {
        GTEST_SKIP() << "Samples.BuggyBits.pdb (net11.0) not found. This is expected if net11.0 is not compiled.";
        return;
    }

    ModuleDebugInfo moduleInfo;

    auto [configuration, mockConfiguration] = CreateConfiguration();
    EXPECT_CALL(mockConfiguration, IsDebugInfoEnabled()).WillRepeatedly(Return(true));

    DebugInfoStore debugInfoStore(nullptr, configuration.get());

    // For Portable PDB, we don't need IMetaDataImport, so pass 0 as moduleId
    debugInfoStore.ParseModuleDebugInfo(0, pdbPath.string(), modulePath.string(), moduleInfo);

    // For .NET Core/5+ PDB (Portable PDB format), the LoadingState should be Portable
    ASSERT_EQ(moduleInfo.LoadingState, SymbolLoadingState::Portable)
        << "Expected Portable PDB format for .NET Core/5+ compilation (net11.0)";

    // Portable PDBs use RID-based lookup
    ASSERT_FALSE(moduleInfo.RidToDebugInfo.empty()) << "Expected RID to debug info mapping for Portable PDB";
    ASSERT_FALSE(moduleInfo.Files.empty()) << "Expected source files in debug info";

    // Every RID owns a slice of the sequence points, and the first visible point of a
    // method gives the same line as its start line.
    ASSERT_EQ(moduleInfo.RidToFirstPoint.size(), moduleInfo.RidToDebugInfo.size() + 1);
    ASSERT_FALSE(moduleInfo.LinePoints.empty());
    for (size_t rid = 0; rid + 1 < moduleInfo.RidToFirstPoint.size(); ++rid)
    {
        auto first = moduleInfo.RidToFirstPoint[rid];
        auto last = moduleInfo.RidToFirstPoint[rid + 1];
        ASSERT_LE(first, last);
        if (first < last)
        {
            std::span<const SequencePointLine> points(moduleInfo.LinePoints.data() + first, last - first);
            EXPECT_EQ(DebugInfoStore::FindLine(points, points.front().ILOffset), moduleInfo.RidToDebugInfo[rid].StartLine);
        }
    }
}

namespace {
PPDB::SeqPoint Point(uint32_t ilOffset, uint32_t line, size_t document = 1)
{
    return {ilOffset, line, 1, line, 10, document};
}
} // namespace

TEST(DebugInfoStoreTest, AppendLinePoints_SkipsHiddenPointsAndGivesLineZeroToOtherDocuments)
{
    std::vector<PPDB::SeqPoint> points{
        Point(0x00, 10),
        Point(0x04, 0xfeefee),     // hidden
        Point(0x08, 12),
        Point(0x0c, 40, 2),        // #line or partial method in another file
        Point(0x10, 13),
    };

    std::vector<SequencePointLine> lines;
    DebugInfoStore::AppendLinePoints(points, 1, lines);

    ASSERT_EQ(lines.size(), 4);
    EXPECT_EQ(lines[0].ILOffset, 0x00u);
    EXPECT_EQ(lines[0].Line, 10u);
    EXPECT_EQ(lines[1].ILOffset, 0x08u);
    EXPECT_EQ(lines[1].Line, 12u);
    EXPECT_EQ(lines[2].ILOffset, 0x0cu);
    EXPECT_EQ(lines[2].Line, 0u);
    EXPECT_EQ(lines[3].ILOffset, 0x10u);
    EXPECT_EQ(lines[3].Line, 13u);

    EXPECT_EQ(DebugInfoStore::FindLine(lines, 0x0b), 12u);
    EXPECT_EQ(DebugInfoStore::FindLine(lines, 0x0c), 0u);
    EXPECT_EQ(DebugInfoStore::FindLine(lines, 0x0f), 0u);
    EXPECT_EQ(DebugInfoStore::FindLine(lines, 0x10), 13u);
}

TEST(DebugInfoStoreTest, FindLine_UsesTheLastPointAtOrBeforeTheOffset)
{
    std::vector<SequencePointLine> lines{{0x02, 10}, {0x08, 12}, {0x10, 13}};

    EXPECT_EQ(DebugInfoStore::FindLine(lines, 0x02), 10u);
    EXPECT_EQ(DebugInfoStore::FindLine(lines, 0x07), 10u);
    EXPECT_EQ(DebugInfoStore::FindLine(lines, 0x08), 12u);
    EXPECT_EQ(DebugInfoStore::FindLine(lines, 0x0f), 12u);
    EXPECT_EQ(DebugInfoStore::FindLine(lines, 0x10), 13u);
    EXPECT_EQ(DebugInfoStore::FindLine(lines, 0x400), 13u);
}

TEST(DebugInfoStoreTest, FindLine_OffsetBeforeFirstPointGivesFirstLine)
{
    std::vector<SequencePointLine> lines{{0x02, 10}, {0x08, 12}};

    EXPECT_EQ(DebugInfoStore::FindLine(lines, 0x00), 10u);
}

TEST(DebugInfoStoreTest, FindLine_NoPointsGivesZero)
{
    std::vector<SequencePointLine> lines;

    EXPECT_EQ(DebugInfoStore::FindLine(lines, 0x00), 0u);
}

// Parses SamplePdb (see SamplePdb.h) from disk, like in production.
class DebugInfoStoreSamplePdbTest : public ::testing::Test
{
protected:
    static constexpr ModuleID Module = 0xA1;
    static constexpr ModuleID OtherModule = 0xA2;
    static constexpr mdMethodDef Mapped = 0x06000001;
    static constexpr mdMethodDef Plain = 0x06000002;

    void SetUp() override
    {
        _directory = fs::path(::testing::TempDir()) / ::testing::UnitTest::GetInstance()->current_test_info()->name();
        fs::create_directories(_directory);
        std::ofstream(_directory / "Lines.pdb", std::ios::binary)
            .write(reinterpret_cast<const char*>(SamplePdb), sizeof(SamplePdb));

        EXPECT_CALL(_mockConfiguration, IsDebugInfoEnabled()).WillRepeatedly(Return(true));
        _store = std::make_unique<DebugInfoStore>(&_profiler, _configuration.get());

        ON_CALL(_profiler, GetModuleInfo2)
            .WillByDefault([this](ModuleID moduleId, LPCBYTE*, ULONG size, ULONG* pCount, WCHAR* pName, AssemblyID*, DWORD* pFlags) {
                *pFlags = Flags;
                auto path = shared::ToWSTRING(ModulePath());
                *pCount = static_cast<ULONG>(path.size() + 1);
                if (pName != nullptr)
                {
                    std::memcpy(pName, path.c_str(), size * sizeof(WCHAR));
                }
                else
                {
                    ++ParsingCount;
                    if (OnParsing)
                    {
                        OnParsing(moduleId);
                    }
                }
                return S_OK;
            });
    }

    void TearDown() override
    {
        std::error_code ec;
        fs::remove_all(_directory, ec);
    }

    SymbolDebugInfo Get(ModuleID moduleId, mdMethodDef methodDef)
    {
        return _store->Get(moduleId, methodDef, ModuleUnloads::Snapshot(_unloads));
    }

    void RemoveModule(ModuleID moduleId)
    {
        _unloads.Add(moduleId);
        _store->RemoveModule(moduleId);
    }

    std::string ModulePath() const
    {
        return (_directory / "Lines.dll").string();
    }

    std::function<void(ModuleID)> OnParsing;
    int ParsingCount = 0;
    DWORD Flags = COR_PRF_MODULE_DISK;

private:
    fs::path _directory;
    ::testing::NiceMock<MockProfilerInfo> _profiler;
    std::tuple<std::unique_ptr<IConfiguration>, MockConfiguration&> _configurations = CreateConfiguration();
    std::unique_ptr<IConfiguration>& _configuration = std::get<0>(_configurations);
    MockConfiguration& _mockConfiguration = std::get<1>(_configurations);

protected:
    ModuleUnloads _unloads;
    std::unique_ptr<DebugInfoStore> _store;
};

TEST_F(DebugInfoStoreSamplePdbTest, GetLine_CodeFromAnotherDocumentHasNoLine)
{
    EXPECT_EQ(Get(Module, Mapped).File, "/src/Lines.cs");

    EXPECT_EQ(_store->GetLine(Module, Mapped, 0x01), 6u);
    EXPECT_EQ(_store->GetLine(Module, Mapped, 0x03), 0u); // Mapped.cs:800
    EXPECT_EQ(_store->GetLine(Module, Mapped, 0x09), 0u); // Mapped.cs:801
    EXPECT_EQ(_store->GetLine(Module, Mapped, 0x0b), 11u);
}

TEST_F(DebugInfoStoreSamplePdbTest, Get_CollectibleModuleHasNoLines)
{
    EXPECT_TRUE(Get(Module, Mapped).HasLines);

    Flags |= COR_PRF_MODULE_COLLECTIBLE;
    const auto symbol = Get(OtherModule, Mapped);
    EXPECT_EQ(symbol.File, "/src/Lines.cs");
    EXPECT_EQ(symbol.StartLine, 5u);
    EXPECT_FALSE(symbol.HasLines);
}

TEST_F(DebugInfoStoreSamplePdbTest, RemoveModule_FreesTheModuleButNotTheFileNamesInUse)
{
    Get(OtherModule, Mapped);
    const auto sizeBefore = _store->GetMemorySize();

    const auto file = Get(Module, Mapped).File;
    EXPECT_EQ(_store->GetLine(Module, Mapped, 0x01), 6u);
    EXPECT_GT(_store->GetMemorySize(), sizeBefore);

    RemoveModule(Module);
    EXPECT_EQ(_store->GetMemorySize(), sizeBefore);
    EXPECT_EQ(_store->GetLine(Module, Mapped, 0x01), 0u);
    EXPECT_EQ(_store->GetLine(OtherModule, Mapped, 0x01), 6u);

    RemoveModule(OtherModule);
    EXPECT_EQ(file, "/src/Lines.cs");
    // the same string is used again when the module comes back
    EXPECT_EQ(Get(Module, Plain).File.data(), file.data());
    EXPECT_EQ(_store->GetLine(Module, Mapped, 0x01), 6u);
}

TEST_F(DebugInfoStoreSamplePdbTest, GetMemorySize_CountsTheSequencePoints)
{
    // The first module also grows the containers.
    Get(OtherModule, Mapped);
    const auto sizeBefore = _store->GetMemorySize();
    Get(Module, Mapped);

    ModuleDebugInfo info;
    info.ModulePath = fs::path(shared::ToWSTRING(ModulePath()).c_str()).string();
    _store->ParseModuleDebugInfo(Module, fs::path(ModulePath()).replace_extension(".pdb").string(), ModulePath(), info);
    ASSERT_FALSE(info.LinePoints.empty());
    const auto size = info.GetMemorySize();
    EXPECT_EQ(_store->GetMemorySize() - sizeBefore, size);

    const auto pointsSize = info.LinePoints.capacity() * sizeof(SequencePointLine) + info.RidToFirstPoint.capacity() * sizeof(std::uint32_t);
    std::vector<SequencePointLine>().swap(info.LinePoints);
    std::vector<std::uint32_t>().swap(info.RidToFirstPoint);
    EXPECT_EQ(info.GetMemorySize() + pointsSize, size);
}

TEST_F(DebugInfoStoreSamplePdbTest, Get_ModuleUnloadedDuringTheParsingIsNotCached)
{
    OnParsing = [this](ModuleID moduleId) {
        OnParsing = nullptr;
        RemoveModule(moduleId);
    };

    EXPECT_EQ(Get(Module, Mapped).File, "/src/Lines.cs");
    EXPECT_EQ(_store->GetLine(Module, Mapped, 0x01), 0u);

    Get(Module, Mapped);
    EXPECT_EQ(ParsingCount, 2);
    EXPECT_EQ(_store->GetLine(Module, Mapped, 0x01), 6u);
}

TEST_F(DebugInfoStoreSamplePdbTest, Get_ModuleUnloadedBeforeTheParsingIsNotCached)
{
    const ModuleUnloads::Snapshot snapshot(_unloads);
    RemoveModule(Module);

    EXPECT_EQ(_store->Get(Module, Mapped, snapshot).File, "/src/Lines.cs");
    EXPECT_EQ(_store->GetLine(Module, Mapped, 0x01), 0u);
}

TEST_F(DebugInfoStoreSamplePdbTest, Get_AnotherModuleUnloadedDuringTheParsingChangesNothing)
{
    OnParsing = [this](ModuleID) { RemoveModule(OtherModule); };

    Get(Module, Mapped);
    Get(Module, Mapped);
    EXPECT_EQ(ParsingCount, 1);
    EXPECT_EQ(_store->GetLine(Module, Mapped, 0x01), 6u);
}

TEST_F(DebugInfoStoreSamplePdbTest, ReadersDoNotWaitForTheParsingOfAnotherModule)
{
    Get(OtherModule, Mapped);

    std::future<std::pair<std::uint32_t, std::uint32_t>> reader;
    auto status = std::future_status::timeout;
    OnParsing = [&](ModuleID) {
        reader = std::async(std::launch::async, [this] {
            return std::make_pair(_store->GetLine(OtherModule, Mapped, 0x01), Get(OtherModule, Plain).StartLine);
        });
        // The timeout only bounds a failure: the parsing goes on once the reader is done.
        status = reader.wait_for(std::chrono::seconds(10));
    };
    Get(Module, Mapped);

    EXPECT_EQ(status, std::future_status::ready);
    EXPECT_EQ(reader.get(), std::make_pair(6u, 15u));
}
