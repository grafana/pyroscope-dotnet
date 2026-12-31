// Unless explicitly stated otherwise all files in this repository are licensed under the Apache 2 License.
// This product includes software developed at Datadog (https://www.datadoghq.com/). Copyright 2022 Datadog, Inc.

#pragma once

// from dotnet coreclr includes
#include "cor.h"
#include "corprof.h"
// end

#include "IMemoryFootprintProvider.h"
#include "ModuleUnloads.h"

#include <string_view>
#include <cstdint>

struct SymbolDebugInfo
{
public:
    std::string_view File;
    std::uint32_t StartLine = 0;
    bool HasLines = false; // whether GetLine can find lines in this method
};

class IDebugInfoStore : public IMemoryFootprintProvider
{
public:
    virtual ~IDebugInfoStore() = default;
    virtual SymbolDebugInfo Get(ModuleID moduleId, mdMethodDef methodDef, const ModuleUnloads::Snapshot& unloads) = 0;

    // Source line of the sequence point covering ilOffset, or 0 when unknown.
    virtual std::uint32_t GetLine(ModuleID moduleId, mdMethodDef methodDef, std::uint32_t ilOffset)
    {
        return 0;
    }

    virtual void RemoveModule(ModuleID moduleId)
    {
    }
};