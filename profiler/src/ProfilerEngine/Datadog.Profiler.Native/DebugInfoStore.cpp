// Unless explicitly stated otherwise all files in this repository are licensed under the Apache 2 License.
// This product includes software developed at Datadog (https://www.datadoghq.com/). Copyright 2022 Datadog, Inc.

#include "DebugInfoStore.h"

#include <algorithm>

#include "COMHelpers.h"
#include "IConfiguration.h"
#include "Log.h"

#include "shared/src/native-src/string.h"

#define GUID_DEFINED
#define MDTOKEN_DEFINED
#include "shared/src/native-lib/PPDB/inc/PPDBReader.hpp"
#undef MDTOKEN_DEFINED
#undef GUID_DEFINED

#ifdef _WINDOWS
#include <atlbase.h>
#include "..\Datadog.Profiler.Native.Windows\DbgHelpParser.h"
#include "..\Datadog.Profiler.Native.Windows\SymPdbParser.h"
#include "HResultConverter.h"
#endif

const std::string DebugInfoStore::NoFileFound = "";
const std::uint32_t DebugInfoStore::NoStartLine = 0;

DebugInfoStore::DebugInfoStore(ICorProfilerInfo4* profilerInfo, IConfiguration* _configuration) noexcept :
    _profilerInfo{profilerInfo},
    _isEnabled{_configuration->IsDebugInfoEnabled()},
    _cachedItemsSize(0)
{
}

SymbolDebugInfo DebugInfoStore::Get(ModuleID moduleId, mdMethodDef methodDef)
{
    if (!_isEnabled)
    {
        return {NoFileFound, NoStartLine};
    }

    if (auto symbol = FindSymbol(moduleId, methodDef))
    {
        return *symbol;
    }

    std::lock_guard parsingLock(_parsingMutex);
    // another thread may have parsed the module in the meantime
    if (auto symbol = FindSymbol(moduleId, methodDef))
    {
        return *symbol;
    }

    std::uint64_t unloadCount;
    {
        std::shared_lock lock(_modulesMutex);
        unloadCount = _unloadCount;
    }

    auto info = ParseModuleDebugInfo(moduleId);

    std::unique_lock lock(_modulesMutex);
    // A module was unloaded meanwhile: this ModuleID may already be reused.
    if (unloadCount != _unloadCount)
    {
        return GetSymbol(info, moduleId, methodDef);
    }
    auto& stored = _modulesInfo[moduleId];
    stored = std::move(info);
    _cachedItemsSize.fetch_add(stored.GetMemorySize(), std::memory_order_relaxed);
    return GetSymbol(stored, moduleId, methodDef);
}

void DebugInfoStore::RemoveModule(ModuleID moduleId)
{
    std::unique_lock lock(_modulesMutex);
    ++_unloadCount;
    auto it = _modulesInfo.find(moduleId);
    if (it != _modulesInfo.end())
    {
        _cachedItemsSize.fetch_sub(it->second.GetMemorySize(), std::memory_order_relaxed);
        _modulesInfo.erase(it);
    }
}

std::optional<SymbolDebugInfo> DebugInfoStore::FindSymbol(ModuleID moduleId, mdMethodDef methodDef)
{
    std::unique_lock lock(_modulesMutex);
    auto it = _modulesInfo.find(moduleId);
    if (it == _modulesInfo.end())
    {
        return std::nullopt;
    }
    return GetSymbol(it->second, moduleId, methodDef);
}

SymbolDebugInfo DebugInfoStore::GetSymbol(ModuleDebugInfo& info, ModuleID moduleId, mdMethodDef methodDef)
{
    // we should support 2 situations:
    //  - portable .pdb was found and we can use methodDef as RID
    //  - only windows .pdb was found and we have rebuilt the RID
    if ((info.LoadingState == SymbolLoadingState::Portable) || (info.LoadingState == SymbolLoadingState::Windows))
    {
        auto rid = RidFromToken(methodDef);
        auto symbol = GetFromRID(info, moduleId, rid);
        auto [file, inserted] = _fileNames.emplace(symbol.File);
        if (inserted)
        {
            _cachedItemsSize.fetch_add(file->capacity(), std::memory_order_relaxed);
        }
        // The runtime can free collectible code while it is still asked about it, and crashes.
        const auto hasLines = info.LoadingState == SymbolLoadingState::Portable && !info.IsCollectible;
        return {*file, symbol.StartLine, hasLines};
    }

    return {NoFileFound, NoStartLine};
}

ModuleDebugInfo DebugInfoStore::ParseModuleDebugInfo(ModuleID moduleId)
{
    ModuleDebugInfo moduleInfo;

    fs::path filePath = GetModuleFilePath(moduleId, moduleInfo.IsCollectible);
    moduleInfo.ModulePath = filePath.string();

    if (!filePath.has_extension() || (filePath.extension() != ".dll" && filePath.extension() != ".exe"))
    {
        Log::Debug("Unrecognized file path: ", filePath, ". No debug info will be retrieved for module ID", moduleId);
        return moduleInfo;
    }

    auto pdbFile = filePath.parent_path() / filePath.filename().replace_extension(".pdb");

    std::error_code ec;
    if (!fs::exists(pdbFile, ec))
    {
        // TODO: we may supply other path to search for the pdb file
        Log::Info("No PDB file (associated to module ", filePath, ")`", pdbFile.filename(), "` was found in ", filePath.parent_path());
        return moduleInfo;
    }

    Log::Debug("Parsing ", pdbFile, " pdb file. (for module ", filePath,")");

    ParseModuleDebugInfo(moduleId, pdbFile.string(), filePath.string(), moduleInfo);
    return moduleInfo;
}

void DebugInfoStore::ParseModuleDebugInfo(ModuleID moduleId, const std::string& pdbFilename, const std::string& moduleFilename, ModuleDebugInfo& moduleInfo)
{
    // first, try to load the symbols via Portable PDB
    if (TryLoadSymbolsWithPortable(pdbFilename, moduleFilename, moduleInfo))
    {
        Log::Debug("PDB file ", pdbFilename, " parsed successfully (for module ", moduleFilename, ")");
        return;
    }

#ifdef _WINDOWS
    // try to load the symbols via Windows PDB parsers as a fallback
    if (moduleInfo.LoadingState != SymbolLoadingState::Portable)
    {
        if (TryLoadSymbolsWithSym(moduleId, pdbFilename, moduleFilename, moduleInfo))
        {
            Log::Debug("PDB file ", pdbFilename, " parsed successfully with Sym (for module ", moduleFilename, ")");
            return;
        }
        if (TryLoadSymbolsWithDbgHelp(pdbFilename, moduleInfo))
        {
            Log::Debug("PDB file ", pdbFilename, " parsed successfully with DbgHelp (for module ", moduleFilename, ")");
        }
        else
        {
            moduleInfo.LoadingState = SymbolLoadingState::Failed;
            Log::Debug("Failed to parse debug info from ", pdbFilename, " with DbgHelp (for module ", moduleFilename, ")");
        }
    }
#else
    moduleInfo.LoadingState = SymbolLoadingState::Failed;
#endif
}

std::uint32_t DebugInfoStore::GetLine(ModuleID moduleId, mdMethodDef methodDef, std::uint32_t ilOffset)
{
    if (!_isEnabled)
    {
        return 0;
    }

    std::shared_lock lock(_modulesMutex);

    // Get() parses the module first, so a module not seen yet has no lines to give.
    auto it = _modulesInfo.find(moduleId);
    if (it == _modulesInfo.cend() || it->second.LoadingState != SymbolLoadingState::Portable)
    {
        return 0;
    }

    const auto& info = it->second;
    auto rid = RidFromToken(methodDef);
    if (rid + 1 >= info.RidToFirstPoint.size())
    {
        return 0;
    }

    auto first = info.RidToFirstPoint[rid];
    auto last = info.RidToFirstPoint[rid + 1];
    return FindLine(std::span<const SequencePointLine>(info.LinePoints.data() + first, last - first), ilOffset);
}

void DebugInfoStore::AppendLinePoints(const std::vector<PPDB::SeqPoint>& points, std::size_t initialDocument, std::vector<SequencePointLine>& out)
{
    for (const auto& point : points)
    {
        if (point.StartLine == 0xfeefee || point.EndLine == 0xfeefee)
        {
            continue;
        }
        out.push_back({point.ILOffset, point.DocumentIndex == initialDocument ? point.StartLine : 0});
    }
}

std::uint32_t DebugInfoStore::FindLine(std::span<const SequencePointLine> points, std::uint32_t ilOffset)
{
    if (points.empty())
    {
        return 0;
    }

    auto it = std::upper_bound(points.begin(), points.end(), ilOffset,
        [](std::uint32_t offset, const SequencePointLine& point) { return offset < point.ILOffset; });
    if (it == points.begin())
    {
        return points.front().Line;
    }
    return std::prev(it)->Line;
}

bool DebugInfoStore::TryLoadSymbolsWithPortable(const std::string& pdbFilename, const std::string& moduleFilename, ModuleDebugInfo& moduleInfo)
{
    try
    {
        auto r = PPDB::PortablePdbReader::CreateReader(pdbFilename.c_str());
        auto m = r->GetNamedEntry<PPDB::MetadataStreamReader>();
        auto dtTable = m->GetTableReader<PPDB::DocumentTableReader>();
        if (dtTable == nullptr)
        {
            Log::Warn("Unable to get the DocumentTable from the PDB file ", pdbFilename, ".");
            return false;
        }

        Log::Debug("Reading DocumentTable: ", dtTable->RowCount(), " document(s)");
        moduleInfo.Files.reserve(dtTable->RowCount() + 1); // + the special case described below
        // we add empty string for the first document at index 0
        // to handle the case where a symbol has no associated document
        moduleInfo.Files.push_back(NoFileFound);
        for (size_t i = 1; i <= dtTable->RowCount(); ++i)
        {
            PPDB::DocumentTableReader::Row row;
            dtTable->SetRow(i);
            dtTable->NextRow(row);

            moduleInfo.Files.push_back(row.Name);
        }

        auto mdiTable = m->GetTableReader<PPDB::MethodDebugInformationTableReader>();
        Log::Debug("Reading MethodDebugInformationTable: ", mdiTable->RowCount(), " row(s)");

        moduleInfo.RidToDebugInfo.reserve(mdiTable->RowCount() + 1);
        moduleInfo.RidToFirstPoint.reserve(mdiTable->RowCount() + 2);

        // Just in case a RID ended up to 0 due to a bug
        moduleInfo.RidToDebugInfo.push_back({NoFileFound, NoStartLine});
        moduleInfo.RidToFirstPoint.push_back(0);
        for (size_t i = 1; i <= mdiTable->RowCount(); ++i)
        {
            PPDB::MethodDebugInformationTableReader::Row row;
            mdiTable->SetRow(i);
            mdiTable->NextRow(row);
            moduleInfo.RidToFirstPoint.push_back(static_cast<std::uint32_t>(moduleInfo.LinePoints.size()));
            AppendLinePoints(row.Points, row.InitialDocument, moduleInfo.LinePoints);
            std::uint32_t startLine = 0;
            for (const auto& s : row.Points)
            {
                // Check if it's reasonable to get the first point with a valid StartLine
                if (s.StartLine != 0xfeefee && s.EndLine != 0xfeefee)
                {
                    startLine = s.StartLine;
                    break;
                }
            }
            moduleInfo.RidToDebugInfo.emplace_back() = {moduleInfo.Files[row.InitialDocument], startLine};
        }
        moduleInfo.RidToFirstPoint.push_back(static_cast<std::uint32_t>(moduleInfo.LinePoints.size()));
        moduleInfo.LinePoints.shrink_to_fit();
        moduleInfo.LoadingState = SymbolLoadingState::Portable;

        // Log memory size of loaded symbols
        if (Log::IsDebugEnabled())
        {
            auto memorySize = moduleInfo.GetMemorySize();
            Log::Debug("Loaded symbols from Portable PDB for module ", moduleFilename,
                       ". Memory size: ", memorySize, " bytes (",
                       moduleInfo.Files.size(), " files, ",
                       moduleInfo.RidToDebugInfo.size(), " methods)");
        }

        return true;
    }
    catch (PPDB::Exception const& ec)
    {
        Log::Warn("Failed to parse debug info from ", pdbFilename,
                  ".(Module: ", moduleFilename, "Error name: ", ec.Name, ", code: ", std::hex, static_cast<std::uint32_t>(ec.Error), ", metadata table: ", static_cast<std::uint32_t>(ec.Table), ")");
    }
    catch (...)
    {
        Log::Warn("Unexpected error happened while parsing the pdb file (Module: ", moduleFilename, "): ", pdbFilename);
    }

    return false;
}


#ifdef _WINDOWS
bool DebugInfoStore::TryLoadSymbolsWithSym(ModuleID moduleId, const std::string& pdbFile, const std::string& moduleFile, ModuleDebugInfo& moduleInfo)
{
    // clear the module info in case some partial data was loaded
    moduleInfo.RidToDebugInfo.clear();

    moduleInfo.Files.clear();
    moduleInfo.Files.reserve(DEFAULT_RESERVE_SIZE);
    // still need to have the first file as empty string
    moduleInfo.Files.push_back(NoFileFound);

    // Get the IMetaDataImport from the ModuleID
    CComPtr<IMetaDataImport> pMetaDataImport;
    HRESULT hr = _profilerInfo->GetModuleMetaData(moduleId, CorOpenFlags::ofRead, IID_IMetaDataImport, reinterpret_cast<IUnknown**>(&pMetaDataImport));
    if (FAILED(hr))
    {
        Log::Debug("GetModuleMetaData() failed with HRESULT = ", HResultConverter::ToStringWithCode(hr));
        return false;
    }

    // the module LoadingState is set by the parser in case of success
    SymParser parser;
    bool success = parser.LoadPdbFile(pMetaDataImport, &moduleInfo, pdbFile, moduleFile);

    return success;
}

bool DebugInfoStore::TryLoadSymbolsWithDbgHelp(const std::string& pdbFile, ModuleDebugInfo& moduleInfo)
{
    // clear the module info in case some partial data was loaded
    moduleInfo.RidToDebugInfo.clear();

    moduleInfo.Files.clear();
    moduleInfo.Files.reserve(DEFAULT_RESERVE_SIZE);
    // still need to have the first file as empty string
    moduleInfo.Files.push_back(NoFileFound);

    // the module LoadingState is set by the parser in case of success
    DbgHelpParser parser;
    bool success = parser.LoadPdbFile(&moduleInfo, pdbFile);

    return success;
}
#endif

fs::path DebugInfoStore::GetModuleFilePath(ModuleID moduleId, bool& isCollectible) const
{
    ULONG nameCharCount = 0;
    DWORD flags = 0;
    // 2 steps way to get the assembly name (get the buffer size first and then fill it up with the name)
    auto hr = _profilerInfo->GetModuleInfo2(moduleId, 0, nameCharCount, &nameCharCount, nullptr, 0, &flags);
    if (FAILED(hr))
    {
        return {};
    }

    auto buffer = std::make_unique<WCHAR[]>(nameCharCount);
    hr = _profilerInfo->GetModuleInfo2(moduleId, 0, nameCharCount, &nameCharCount, buffer.get(), 0, &flags);
    // maybe check flags if the file is on disk or at least accessible
    if (FAILED(hr))
    {
        return {};
    }

    isCollectible = (flags & COR_PRF_MODULE_COLLECTIBLE) != 0;
    return buffer.get();
}

DebugInfoStore::MemoryStats DebugInfoStore::ComputeMemoryStats() const
{
    std::shared_lock lock(_modulesMutex);

    MemoryStats stats{};
    stats.baseSize = sizeof(DebugInfoStore);
    stats.modulesMapBuckets = _modulesInfo.bucket_count();
    stats.moduleCount = _modulesInfo.size();
    stats.modulesMapSize = stats.modulesMapBuckets * (sizeof(ModuleID) + sizeof(ModuleDebugInfo) + sizeof(void*));

    // Calculate memory for each ModuleDebugInfo
    for (const auto& [moduleId, moduleInfo] : _modulesInfo)
    {
        stats.moduleInfosSize += moduleInfo.GetMemorySize();
    }

    stats.fileNamesSize = _fileNames.bucket_count() * sizeof(void*) + _fileNames.size() * (sizeof(std::string) + sizeof(void*));
    for (const auto& file : _fileNames)
    {
        stats.fileNamesSize += file.capacity();
    }

    return stats;
}

size_t DebugInfoStore::GetMemorySize() const
{
    std::shared_lock lock(_modulesMutex);

    size_t totalSize = sizeof(DebugInfoStore);

    // Calculate container overhead on-demand
    totalSize += _modulesInfo.bucket_count() * (sizeof(ModuleID) + sizeof(ModuleDebugInfo) + sizeof(void*));

    totalSize += _fileNames.bucket_count() * sizeof(void*) + _fileNames.size() * (sizeof(std::string) + sizeof(void*));

    // Add cached items size (updated incrementally)
    totalSize += _cachedItemsSize.load(std::memory_order_relaxed);

    return totalSize;
}

void DebugInfoStore::LogMemoryBreakdown() const
{
    auto stats = ComputeMemoryStats();

    Log::Debug("DebugInfoStore Memory Breakdown:");
    Log::Debug("  Base object size:        ", stats.baseSize, " bytes");
    Log::Debug("  Modules map:             ", stats.modulesMapSize, " bytes (", stats.moduleCount, " entries, ", stats.modulesMapBuckets, " buckets)");
    Log::Debug("  Module infos content:    ", stats.moduleInfosSize, " bytes");
    Log::Debug("  File names:              ", stats.fileNamesSize, " bytes");
    Log::Debug("  Total memory:            ", stats.GetTotal(), " bytes (", (stats.GetTotal() / 1024.0), " KB)");
}