// Unless explicitly stated otherwise all files in this repository are licensed under the Apache 2 License.
// This product includes software developed at Datadog (https://www.datadoghq.com/). Copyright 2022 Datadog, Inc.

#include "gtest/gtest.h"

#include <chrono>
#include <memory>
#include <unordered_map>
#include <vector>

#include "AppDomainStoreHelper.h"
#include "CallstackProvider.h"
#include "CpuTimeProvider.h"
#include "FrameStoreHelper.h"
#include "IAppDomainStore.h"
#include "IFrameStore.h"
#include "MemoryResourceManager.h"
#include "ProfilerMockedInterface.h"
#include "RawCpuSample.h"
#include "RawSampleTransformer.h"
#include "RawWallTimeSample.h"
#include "RuntimeIdStoreHelper.h"
#include "SampleValueTypeProvider.h"
#include "WallTimeProvider.h"
#include "async_ref_counted_string.h"
#include "JavaProfilerTags.h"

#include "shared/src/native-src/dd_memory_resource.hpp"

using namespace std::chrono_literals;

// AsyncRefCountedString and Tags must be initialized before any label creation
class ProviderTestEnvironment : public ::testing::Environment
{
public:
    void SetUp() override
    {
        google::javaprofiler::AsyncRefCountedString::Init();
        google::javaprofiler::Tags::Init();
    }
};

// Register the environment (executed once before all tests in this binary)
static ::testing::Environment* const providerEnv =
    ::testing::AddGlobalTestEnvironment(new ProviderTestEnvironment);

CallstackProvider callstackProvider(MemoryResourceManager::GetDefault());

RawWallTimeSample GetWallTimeRawSample(
    std::uint64_t timeStamp,
    std::uint64_t duration,
    AppDomainID appDomainId,
    std::uint64_t traceId,
    std::uint64_t spanId,
    size_t frameCount)
{
    RawWallTimeSample raw;
    raw.Timestamp = std::chrono::nanoseconds(timeStamp);
    raw.Duration = std::chrono::nanoseconds(duration);
    raw.AppDomainId = appDomainId;
    raw.TraceContext = TraceContext{
        ._currentLocalRootSpanId = traceId,
        ._currentTraceIdHi = 0,
        ._currentTraceIdLo = spanId,
    };

    raw.Stack = callstackProvider.Get();
    for (size_t i = 0; i < frameCount; i++)
    {
        raw.Stack.Add(i + 1); // instruction pointers start at 1 (convention in this test)
    }

    // skip thread info resolution
    raw.ThreadInfo = nullptr;

    return raw;
}

RawCpuSample GetRawCpuSample(
    std::uint64_t timeStamp,
    std::uint64_t duration,
    AppDomainID appDomainId,
    std::uint64_t traceId,
    std::uint64_t spanId,
    size_t frameCount)
{
    RawCpuSample raw;
    raw.Timestamp = std::chrono::nanoseconds(timeStamp);
    raw.Duration = std::chrono::nanoseconds(duration); // in nanoseconds
    raw.AppDomainId = appDomainId;
    raw.TraceContext = TraceContext{
        ._currentLocalRootSpanId = traceId,
        ._currentTraceIdHi = 0,
        ._currentTraceIdLo = spanId,
    };

    raw.Stack = callstackProvider.Get();
    for (size_t i = 0; i < frameCount; i++)
    {
        raw.Stack.Add(i + 1); // instruction pointers start at 1 (convention in this test)
    }

    // skip thread info resolution
    raw.ThreadInfo = nullptr;

    return raw;
}

TEST(WallTimeProviderTest, CheckNoMissingSample)
{
    // collect samples and check none are missing on the provider side (just count)
    auto frameStore = FrameStoreHelper(true, "Frame", 1);
    auto appDomainStore = AppDomainStoreHelper(2);
    auto valueTypeProvider = SampleValueTypeProvider();
    MockRuntimeIdStore runtimeIdStore;

    std::string expectedRuntimeId = "MyRid";
    EXPECT_CALL(runtimeIdStore, GetId(::testing::_)).WillRepeatedly(::testing::Return(expectedRuntimeId.c_str()));

    RawSampleTransformer transformer(&frameStore, &appDomainStore, &runtimeIdStore);
    WallTimeProvider provider(valueTypeProvider, &transformer, shared::pmr::get_default_resource());
    Sample::ValuesCount = 1;
    provider.Start();

    // check the number of samples: 3 here
    provider.Add(RawWallTimeSample());
    provider.Add(RawWallTimeSample());
    provider.Add(RawWallTimeSample());

    auto samples = provider.GetSamples();
    ASSERT_EQ(3, samples->size());

    provider.Stop();
}

TEST(WallTimeProviderTest, CheckAppDomainInfoAndRuntimeId)
{
    // add samples and check their appdomain, and pid labels
    // Note: thread labels cannot be checked because ThreadInfo is nullptr
    auto frameStore = FrameStoreHelper(true, "Frame", 1);
    auto appDomainStore = AppDomainStoreHelper(2);
    auto valueTypeProvider = SampleValueTypeProvider();
    MockRuntimeIdStore runtimeIdStore;

    std::string firstExpectedRuntimeId = "MyRid";
    EXPECT_CALL(runtimeIdStore, GetId(static_cast<AppDomainID>(1))).WillRepeatedly(::testing::Return(firstExpectedRuntimeId.c_str()));

    std::string secondExpectedRuntimeId = "OtherRid";
    EXPECT_CALL(runtimeIdStore, GetId(static_cast<AppDomainID>(2))).WillRepeatedly(::testing::Return(secondExpectedRuntimeId.c_str()));

    RawSampleTransformer transformer(&frameStore, &appDomainStore, &runtimeIdStore);
    WallTimeProvider provider(valueTypeProvider, &transformer, shared::pmr::get_default_resource());
    Sample::ValuesCount = 1;
    provider.Start();

    std::vector<size_t> expectedAppDomainId{1, 2, 2, 1};
    //                                                       V-- check the appdomains are correct
    provider.Add(GetWallTimeRawSample(0, 0, static_cast<AppDomainID>(expectedAppDomainId[0]), 0, 0, 1));
    provider.Add(GetWallTimeRawSample(0, 0, static_cast<AppDomainID>(expectedAppDomainId[1]), 0, 0, 2));
    provider.Add(GetWallTimeRawSample(0, 0, static_cast<AppDomainID>(expectedAppDomainId[2]), 0, 0, 3));
    provider.Add(GetWallTimeRawSample(0, 0, static_cast<AppDomainID>(expectedAppDomainId[3]), 0, 0, 4));

    // wait for the provider to collect raw samples
    std::this_thread::sleep_for(200ms);

    auto samples = provider.GetSamples();
    provider.Stop();

    size_t currentSample = 0;
    auto sample = std::make_shared<Sample>(0ns, std::string_view{}, 10);

    while (samples->MoveNext(sample))
    {
        const auto& currentRuntimeId = sample->GetRuntimeId();
        if (expectedAppDomainId[currentSample] == 1)
        {
            ASSERT_EQ(currentRuntimeId, firstExpectedRuntimeId);
        }
        else
        {
            ASSERT_EQ(currentRuntimeId, secondExpectedRuntimeId);
        }

        std::stringstream builder;
        builder << "AD_" << expectedAppDomainId[currentSample];
        std::string expectedAppDomainName(builder.str());

        int64_t expectedPid = static_cast<int64_t>(expectedAppDomainId[currentSample]);

        auto labels = sample->GetLabels();
        for (const auto& labelVariant : labels)
        {
            std::visit(LabelsVisitor{
                [&](const StringLabel& label) {
                    if (label.first == Sample::AppDomainNameLabel)
                    {
                        ASSERT_EQ(expectedAppDomainName, *label.second.Get());
                    }
                    else if (
                        (label.first == Sample::ThreadIdLabel) ||
                        (label.first == Sample::ThreadNameLabel))
                    {
                        // can't test thread info
                    }
                    else
                    {
                        // unknown string label
                        ASSERT_TRUE(false);
                    }
                },
                [&](const NumericLabel& label) {
                    if (label.first == Sample::ProcessIdLabel)
                    {
                        ASSERT_EQ(expectedPid, label.second);
                    }
                    else
                    {
                        // unknown numeric label
                        ASSERT_TRUE(false);
                    }
                }
            }, labelVariant);
        }

        currentSample++;
    }
}

TEST(WallTimeProviderTest, CheckFrames)
{
    // add samples and check their frames
    auto frameStore = FrameStoreHelper(true, "Frame", 4);
    auto appDomainStore = AppDomainStoreHelper(1);
    auto valueTypeProvider = SampleValueTypeProvider();
    MockRuntimeIdStore runtimeIdStore;

    std::string expectedRuntimeId = "MyRid";
    EXPECT_CALL(runtimeIdStore, GetId(static_cast<AppDomainID>(1))).WillRepeatedly(::testing::Return(expectedRuntimeId.c_str()));

    RawSampleTransformer transformer(&frameStore, &appDomainStore, &runtimeIdStore);
    WallTimeProvider provider(valueTypeProvider, &transformer, shared::pmr::get_default_resource());
    Sample::ValuesCount = 1;
    provider.Start();

    //                                                                 V-- check the frames are correct
    provider.Add(GetWallTimeRawSample(0, 0, static_cast<AppDomainID>(1), 0, 0, 1));
    provider.Add(GetWallTimeRawSample(0, 0, static_cast<AppDomainID>(1), 0, 0, 2));
    provider.Add(GetWallTimeRawSample(0, 0, static_cast<AppDomainID>(1), 0, 0, 3));
    provider.Add(GetWallTimeRawSample(0, 0, static_cast<AppDomainID>(1), 0, 0, 4));

    // wait for the provider to collect raw samples
    std::this_thread::sleep_for(200ms);

    auto samples = provider.GetSamples();
    provider.Stop();

    std::vector<std::string> expectedFrames =
        {
            "Frame #1",
            "Frame #2",
            "Frame #3",
            "Frame #4",
        };

    std::vector<std::string> expectedModules =
        {
            "module #1",
            "module #2",
            "module #3",
            "module #4",
        };

    auto sample = std::make_shared<Sample>(0ns, std::string_view{}, 10);

    while (samples->MoveNext(sample))
    {
        size_t currentFrame = 0;
        auto frames = sample->GetCallstack();
        for (auto frame : frames)
        {
            ASSERT_EQ(expectedModules[currentFrame], frame.ModuleName);
            ASSERT_EQ(expectedFrames[currentFrame], frame.Frame);

            currentFrame++;
        }
    }
}

TEST(WallTimeProviderTest, CheckValuesAndTimestamp)
{
    // add samples and check their frames
    auto frameStore = FrameStoreHelper(true, "Frame", 1);
    auto appDomainStore = AppDomainStoreHelper(1);
    auto valueTypeProvider = SampleValueTypeProvider();
    MockRuntimeIdStore runtimeIdStore;

    std::string expectedRuntimeId = "MyRid";
    EXPECT_CALL(runtimeIdStore, GetId(::testing::_)).WillRepeatedly(::testing::Return(expectedRuntimeId.c_str()));

    RawSampleTransformer transformer(&frameStore, &appDomainStore, &runtimeIdStore);
    WallTimeProvider provider(valueTypeProvider, &transformer, shared::pmr::get_default_resource());
    Sample::ValuesCount = 1;
    provider.Start();

    //                                V-----V-- check these values are correct
    provider.Add(GetWallTimeRawSample(1000, 10, static_cast<AppDomainID>(1), 0, 0, 1));
    provider.Add(GetWallTimeRawSample(2000, 20, static_cast<AppDomainID>(1), 0, 0, 1));
    provider.Add(GetWallTimeRawSample(3000, 30, static_cast<AppDomainID>(1), 0, 0, 1));
    provider.Add(GetWallTimeRawSample(4000, 40, static_cast<AppDomainID>(1), 0, 0, 1));

    // wait for the provider to collect raw samples
    std::this_thread::sleep_for(200ms);

    auto samples = provider.GetSamples();
    provider.Stop();

    size_t currentSample = 1;
    auto sample = std::make_shared<Sample>(0ns, std::string_view{}, 10);

    while (samples->MoveNext(sample))
    {
        ASSERT_EQ(std::chrono::nanoseconds(currentSample * 1000), sample->GetTimeStamp());

        auto values = sample->GetValues();
        ASSERT_EQ(values.size(), 1);
        for (size_t current = 0; current < values.size(); current++)
        {
            ASSERT_EQ(currentSample * 10, values[current]);
        }

        currentSample++;
    }
}

TEST(CpuTimeProviderTest, CheckValuesAndTimestamp)
{
    // add samples and check their frames
    auto frameStore = FrameStoreHelper(true, "Frame", 1);
    auto appDomainStore = AppDomainStoreHelper(1);
    auto valueTypeProvider = SampleValueTypeProvider();
    RuntimeIdStoreHelper runtimeIdStore;

    RawSampleTransformer transformer(&frameStore, &appDomainStore, &runtimeIdStore);
    CpuTimeProvider provider(valueTypeProvider, &transformer, shared::pmr::get_default_resource());
    Sample::ValuesCount = 2; // CpuTimeDefinitions has 2 value types: cpu and cpu_samples
    provider.Start();

    //                           V-----V-- check these values are correct
    provider.Add(GetRawCpuSample(1000, 10, static_cast<AppDomainID>(1), 0, 0, 1));
    provider.Add(GetRawCpuSample(2000, 20, static_cast<AppDomainID>(1), 0, 0, 1));
    provider.Add(GetRawCpuSample(3000, 30, static_cast<AppDomainID>(1), 0, 0, 1));
    provider.Add(GetRawCpuSample(4000, 40, static_cast<AppDomainID>(1), 0, 0, 1));

    // wait for the provider to collect raw samples
    std::this_thread::sleep_for(200ms);

    auto samples = provider.GetSamples();
    ASSERT_EQ(4, samples->size());
    provider.Stop();

    size_t currentSample = 1;
    auto sample = std::make_shared<Sample>(0ns, std::string_view{}, 10);

    while (samples->MoveNext(sample))
    {
        ASSERT_EQ(std::chrono::nanoseconds(currentSample * 1000), sample->GetTimeStamp());

        auto values = sample->GetValues();
        ASSERT_EQ(values.size(), 2); // cpu (duration) + cpu_samples (count)
        // values[0] = cpu duration in nanoseconds
        ASSERT_EQ(static_cast<int64_t>(currentSample * 10), values[0]);
        // values[1] = cpu sample count (always 1)
        ASSERT_EQ(1, values[1]);

        currentSample++;
    }
}

TEST(RawSampleTransformerTest, OnlyTheFirstIpIsALeafEvenWhenItsFrameIsDropped)
{
    // Native frames are on top of the stack when a thread samples itself: the first
    // managed frame is then a return address.
    class NativeTopFrameStore : public FrameStoreHelper
    {
    public:
        NativeTopFrameStore() : FrameStoreHelper(true, "Frame", 3) {}

        std::pair<bool, FrameInfoView> GetFrame(uintptr_t instructionPointer, bool isReturnAddress) override
        {
            Lookups.emplace_back(instructionPointer, isReturnAddress);
            auto frame = FrameStoreHelper::GetFrame(instructionPointer);
            frame.first = instructionPointer != 1;
            return frame;
        }

        std::vector<std::pair<uintptr_t, bool>> Lookups;
    };

    NativeTopFrameStore frameStore;
    auto appDomainStore = AppDomainStoreHelper(1);
    MockRuntimeIdStore runtimeIdStore;
    EXPECT_CALL(runtimeIdStore, GetId(::testing::_)).WillRepeatedly(::testing::Return("MyRid"));
    RawSampleTransformer transformer(&frameStore, &appDomainStore, &runtimeIdStore);
    Sample::ValuesCount = 1;

    auto sample = transformer.Transform(GetWallTimeRawSample(0, 0, static_cast<AppDomainID>(1), 0, 0, 3), {{0}});

    std::vector<std::pair<uintptr_t, bool>> expected{{1, false}, {2, true}, {3, true}};
    EXPECT_EQ(frameStore.Lookups, expected);
    EXPECT_EQ(sample->GetCallstack().size(), 2);
}
