//
// Created by root on 11/3/22.
//

#pragma once

#include "Sample.h"
#include "TagsHelper.h"
#include "google/v1/profile.pb.h"
#include "IExporter.h"

#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <tuple>

class PprofBuilder
{
public:
    PprofBuilder(std::vector<SampleValueType> sampleTypeDefinitions);
    void AddTraceContext(const Sample& sample, google::v1::Sample* pSample);

    void AddSample(const Sample& sample, std::span<const int64_t> values);
    std::string Build(ProfileTime& startTime, ProfileTime& endTime);

private:
    int64_t AddHexString(std::span<const std::byte> bs);
    int64_t AddString(const std::string_view& sv);
    struct FunctionIds
    {
        int64_t Function;
        int64_t LocationWithoutLine; // 0 until needed
    };

    FunctionIds& AddFunction(int64_t functionName, int64_t moduleName, int64_t filename, uint32_t startLine);
    int64_t AddLocation(int64_t functionName, int64_t moduleName, int64_t filename, uint32_t startLine, uint32_t line);
    int64_t NewLocation(int64_t functionId, uint32_t line);
    void Reset();

    std::mutex _lock;
    int _samplesCount = 0;
    google::v1::Profile _profile;
    std::map<std::string_view, int64_t> _strings;
    std::map<std::tuple<int64_t, int64_t, int64_t, uint32_t>, FunctionIds> _functions;
    std::map<std::pair<int64_t, uint32_t>, int64_t> _locations; // only the ones with a line
    std::vector<SampleValueType> _sampleTypeDefinitions;
    std::string _scratchBuffer;

    int64_t _span_id_str_index{};
    int64_t _trace_id_str_index{};

};
