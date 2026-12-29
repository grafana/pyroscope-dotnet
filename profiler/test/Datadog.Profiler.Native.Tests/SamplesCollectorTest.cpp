// Unless explicitly stated otherwise all files in this repository are licensed under the Apache 2 License.
// This product includes software developed at Datadog (https://www.datadoghq.com/). Copyright 2022 Datadog, Inc.

#include "SamplesCollector.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

#include "Configuration.h"
#include "FakeSamples.h"
#include "IExporter.h"
#include "ISamplesProvider.h"
#include "ProfilerMockedInterface.h"
#include "Sample.h"
#include "SamplesEnumerator.h"
#include "ThreadsCpuManagerHelper.h"

#include <chrono>
#include <list>
#include <utility>
#include <vector>

using ::testing::_;
using ::testing::AnyNumber;
using ::testing::AtLeast;
using ::testing::ByMove;
using ::testing::Invoke;
using ::testing::InvokeWithoutArgs;
using ::testing::Return;
using ::testing::Throw;

using namespace std::chrono_literals;

namespace
{
std::unique_ptr<IExporter> CreateTransparentExporter(std::list<std::shared_ptr<Sample>>& pendingSamples, std::list<std::shared_ptr<Sample>>& exportedSamples)
{
    auto exporter = std::make_unique<testing::NiceMock<MockExporter>>();

    EXPECT_CALL(*exporter, Add(_))
        .WillRepeatedly(Invoke([&pendingSamples](std::shared_ptr<Sample> const& sample) {
            pendingSamples.push_back(sample);
        }));

    EXPECT_CALL(*exporter, Export(_, _, _))
        .WillRepeatedly(Invoke([&pendingSamples, &exportedSamples](ProfileTime&, ProfileTime&, bool) {
            exportedSamples.splice(exportedSamples.end(), std::move(pendingSamples));
            return true;
        }));

    return exporter;
}

template <typename T>
class FakeSamplesProvider : public T
{
public:
    FakeSamplesProvider(std::string_view runtimeId, int nbSamples) :
        _calls{0},
        _runtimeId{runtimeId},
        _nbSamples{nbSamples}
    {
    }

    std::unique_ptr<SamplesEnumerator> GetSamples() override
    {
        _calls++;

        return std::make_unique<FakeSamples>(CreateSamples(_runtimeId, _nbSamples));
    }

    int GetNbCalls()
    {
        return _calls;
    }

    std::shared_ptr<Sample> CreateSample(std::string_view rid)
    {
        static std::string ModuleName = "My module";
        static std::string FunctionName = "My frame";

        auto s = std::make_shared<Sample>(rid);

        s->AddFrame({ModuleName, FunctionName, "", 0});

        return s;
    }

    std::list<std::shared_ptr<Sample>> CreateSamples(std::string_view runtimeId, int nbSamples)
    {
        std::list<std::shared_ptr<Sample>> samples;
        for (int i = 0; i < nbSamples; i++)
        {
            samples.push_back(CreateSample(runtimeId));
        }
        return samples;
    }

    const char* GetName() override
    {
        return "FakeSamplesProvider";
    }

private:
    std::string_view _runtimeId;
    int _nbSamples;
    int _calls;
};
} // namespace

TEST(SamplesCollectorTest, MustCollectSamplesFromTwoProviders)
{
    std::string runtimeId = "MyRid";
    FakeSamplesProvider<ISamplesProvider> samplesProvider(runtimeId, 1);

    std::string runtimeId2 = "MyRid2";
    FakeSamplesProvider<ISamplesProvider> samplesProvider2(runtimeId2, 2);

    auto threadsCpuManagerHelper = ThreadsCpuManagerHelper();

    testing::NiceMock<MockConfiguration> mockConfiguration;
    EXPECT_CALL(mockConfiguration, GetUploadInterval()).Times(1).WillOnce(Return(1000s));

    std::list<std::shared_ptr<Sample>> pendingSamples;
    std::list<std::shared_ptr<Sample>> exportedSamples;

    auto exporter = CreateTransparentExporter(pendingSamples, exportedSamples);
    auto metricsSender = MockMetricsSender();

    auto collector = SamplesCollector(&mockConfiguration, &threadsCpuManagerHelper, exporter.get(), &metricsSender);
    collector.Register(&samplesProvider);
    collector.Register(&samplesProvider2);

    collector.Start();
    // wait for more than process interval so that ProcessSamples() is called multiple times
    std::this_thread::sleep_for(90ms);

    collector.Stop();

    auto exportsCount = samplesProvider.GetNbCalls();
    ASSERT_GE(exportsCount, 2);
    auto exportsCount2 = samplesProvider2.GetNbCalls();
    ASSERT_GE(exportsCount2, 2);

    uint32_t samplesCount1 = 0;
    uint32_t samplesCount2 = 0;

    for (auto const& sample : exportedSamples)
    {
        if (sample->GetRuntimeId() == runtimeId)
        {
            samplesCount1++;
        }
        else if (sample->GetRuntimeId() == runtimeId2)
        {
            samplesCount2++;
        }
        else
        {
            // unexpected
            ASSERT_TRUE(false);
        }
    }

    ASSERT_EQ(samplesCount1, exportsCount);
    ASSERT_EQ(samplesCount2, exportsCount2 * 2);

    exportedSamples.clear();

    { ProfileTime start, end; collector.Export(start, end); }

    ASSERT_EQ(exportedSamples.size(), 0);
    ASSERT_EQ(pendingSamples.size(), 0);
}

TEST(SamplesCollectorTest, MustCollectSamplesFromProviderAndBatchedProvider)
{
    std::string runtimeId = "MyRid";
    FakeSamplesProvider<ISamplesProvider> samplesProvider(runtimeId, 1);

    std::string runtimeId2 = "MyRid2";
    FakeSamplesProvider<IBatchedSamplesProvider> batchedSamplesProvider(runtimeId2, 2);

    auto threadsCpuManagerHelper = ThreadsCpuManagerHelper();

    testing::NiceMock<MockConfiguration> mockConfiguration;
    EXPECT_CALL(mockConfiguration, GetUploadInterval()).Times(1).WillOnce(Return(1000s));

    std::list<std::shared_ptr<Sample>> pendingSamples;
    std::list<std::shared_ptr<Sample>> exportedSamples;

    auto exporter = CreateTransparentExporter(pendingSamples, exportedSamples);
    auto metricsSender = MockMetricsSender();

    auto collector = SamplesCollector(&mockConfiguration, &threadsCpuManagerHelper, exporter.get(), &metricsSender);
    collector.Register(&samplesProvider);
    collector.RegisterBatchedProvider(&batchedSamplesProvider);

    collector.Start();

    // wait for more than process interval so that ProcessSamples() is called at least once for the SamplesProvider
    std::this_thread::sleep_for(90ms);

    collector.Stop();

    auto exportsCount = samplesProvider.GetNbCalls();
    ASSERT_EQ(exportsCount, 2); // 1 at work time + 1 at stop time
    auto exportsCount2 = batchedSamplesProvider.GetNbCalls();
    ASSERT_EQ(exportsCount2, 1); // 1 at export time

    uint32_t samplesCount1 = 0;
    uint32_t samplesCount2 = 0;

    for (auto& sample : exportedSamples)
    {
        if (sample->GetRuntimeId() == runtimeId)
        {
            samplesCount1++;
        }
        else if (sample->GetRuntimeId() == runtimeId2)
        {
            samplesCount2++;
        }
        else
        {
            // unexpected
            ASSERT_TRUE(false);
        }
    }

    ASSERT_EQ(samplesCount1, exportsCount);
    ASSERT_EQ(samplesCount2, exportsCount2 * 2);

    exportedSamples.clear();

    { ProfileTime start, end; collector.Export(start, end); }

    ASSERT_EQ(exportedSamples.size(), 2); // the BatchedSamplesProvider is called once in export
    ASSERT_EQ(pendingSamples.size(), 0);
}

TEST(SamplesCollectorTest, MustStopCollectingSamples)
{
    const std::string runtimeId = "MyRid";
    FakeSamplesProvider<ISamplesProvider> samplesProvider(runtimeId, 1);

    auto threadsCpuManagerHelper = ThreadsCpuManagerHelper();

    testing::NiceMock<MockConfiguration> mockConfiguration;
    EXPECT_CALL(mockConfiguration, GetUploadInterval()).Times(1).WillOnce(Return(1000s));

    testing::NiceMock<MockExporter> mockExporter;
    auto metricsSender = MockMetricsSender();

    auto collector = SamplesCollector(&mockConfiguration, &threadsCpuManagerHelper, &mockExporter, &metricsSender);
    collector.Register(&samplesProvider);

    collector.Start();
    // wait for more than upload interval so that ProcessSamples() is called multiple times
    std::this_thread::sleep_for(90ms);

    collector.Stop();

    auto exportsCount = samplesProvider.GetNbCalls();

    ASSERT_GE(exportsCount, 2);

    std::this_thread::sleep_for(200ms);

    auto newExportsCount = samplesProvider.GetNbCalls();

    ASSERT_EQ(newExportsCount, exportsCount);
}

TEST(SamplesCollectorTest, MustNotFailWhenSendingProfileThrows)
{
    testing::NiceMock<MockConfiguration> mockConfiguration;
    EXPECT_CALL(mockConfiguration, GetUploadInterval()).Times(1).WillOnce(Return(1s));

    testing::NiceMock<MockExporter> mockExporter;
    EXPECT_CALL(mockExporter, Add(_)).Times(AtLeast(1));
    EXPECT_CALL(mockExporter, Export(_, _, _)).Times(AtLeast(1)).WillRepeatedly(Throw(std::exception()));

    const std::string runtimeId = "MyRid";
    FakeSamplesProvider<ISamplesProvider> samplesProvider(runtimeId, 1);

    auto metricsSender = MockMetricsSender();
    ASSERT_FALSE(metricsSender.WasCounterCalled());
    ASSERT_EQ(metricsSender.GetCounterCallCount(), 0u);
    auto threadsCpuManagerHelper = ThreadsCpuManagerHelper();

    auto collector = SamplesCollector(&mockConfiguration, &threadsCpuManagerHelper, &mockExporter, &metricsSender);

    collector.Register(&samplesProvider);

    collector.Start();
    std::this_thread::sleep_for(1s);
    { ProfileTime start, end; collector.Export(start, end); }
    collector.Stop();

    ASSERT_TRUE(metricsSender.WasCounterCalled());
}

TEST(SamplesCollectorTest, MustExportAfterStop)
{
    testing::NiceMock<MockConfiguration> mockConfiguration;
    EXPECT_CALL(mockConfiguration, GetUploadInterval()).Times(1).WillOnce(Return(2s));

    testing::NiceMock<MockExporter> mockExporter;

    // The worker can collect more than once before Stop, so Add has no fixed count.
    int addCount = 0;
    int exportCount = 0;
    EXPECT_CALL(mockExporter, Add(_))
        .WillRepeatedly(Invoke([&addCount](std::shared_ptr<Sample> const&) {
            ++addCount;
        }));
    // the first interval has a random length,
    // so a periodic export may fire during the sleep below
    EXPECT_CALL(mockExporter, Export(_, _, false)).Times(AnyNumber()).WillRepeatedly(Return(true));
    EXPECT_CALL(mockExporter, Export(_, _, true))
        .WillRepeatedly(Invoke([&exportCount](ProfileTime&, ProfileTime&, bool) {
            ++exportCount;
            return true;
        }));

    auto metricsSender = MockMetricsSender();
    ASSERT_FALSE(metricsSender.WasCounterCalled());
    ASSERT_EQ(metricsSender.GetCounterCallCount(), 0u);
    ASSERT_FALSE(metricsSender.WasGaugeCalled());
    ASSERT_EQ(metricsSender.GetGaugeCallCount(), 0u);
    auto threadsCpuManagerHelper = ThreadsCpuManagerHelper();

    const std::string runtimeId = "MyRid";
    FakeSamplesProvider<ISamplesProvider> samplesProvider(runtimeId, 1);

    auto collector = SamplesCollector(&mockConfiguration, &threadsCpuManagerHelper, &mockExporter, &metricsSender);

    collector.Register(&samplesProvider);

    collector.Start();

    std::this_thread::sleep_for(100ms);
    // pyroscope fork: periodic exports are aligned to wall-clock multiples of the upload
    // interval, so one may fire during the sleep above and call the counter.
    auto counterCallsBeforeStop = metricsSender.GetCounterCallCount();
    ASSERT_LE(counterCallsBeforeStop, 1u);

    collector.Stop();

    ASSERT_EQ(exportCount, 1);
    ASSERT_TRUE(metricsSender.WasCounterCalled());
    ASSERT_EQ(metricsSender.GetCounterCallCount(), counterCallsBeforeStop + 1);
    ASSERT_FALSE(metricsSender.WasGaugeCalled());
    ASSERT_EQ(metricsSender.GetGaugeCallCount(), 0u);

    auto addCountAfterStop = addCount;
    auto exportCountAfterStop = exportCount;

    // Nothing signals "no further calls"; wait longer than CollectingPeriod.
    std::this_thread::sleep_for(200ms);

    ASSERT_EQ(addCount, addCountAfterStop);
    ASSERT_EQ(exportCount, exportCountAfterStop);
}

TEST(SamplesCollectorTest, MustNotFailWhenAddingSampleThrows)
{
    const std::string runtimeId = "MyRid";
    FakeSamplesProvider<ISamplesProvider> samplesProvider(runtimeId, 1);

    testing::NiceMock<MockConfiguration> mockConfiguration;
    EXPECT_CALL(mockConfiguration, GetUploadInterval()).Times(1).WillOnce(Return(1s));

    testing::NiceMock<MockExporter> mockExporter;
    EXPECT_CALL(mockExporter, Add(_)).Times(AtLeast(3)).WillOnce(Return()).WillRepeatedly(Throw(std::exception()));
    EXPECT_CALL(mockExporter, Export(_, _, _)).Times(AtLeast(1)).WillRepeatedly(Return(true)); // At least once when stopping

    auto metricsSender = MockMetricsSender();
    auto threadsCpuManagerHelper = ThreadsCpuManagerHelper();

    auto collector = SamplesCollector(&mockConfiguration, &threadsCpuManagerHelper, &mockExporter, &metricsSender);

    collector.Register(&samplesProvider);

    collector.Start();
    std::this_thread::sleep_for(200ms);
    collector.Stop();

    ASSERT_GT(samplesProvider.GetNbCalls(), 1);
}

TEST(SamplesCollectorTest, MustdNotAddSampleInExporterIfEmptyCallstack)
{
    testing::NiceMock<MockConfiguration> mockConfiguration;
    EXPECT_CALL(mockConfiguration, GetUploadInterval()).Times(1).WillOnce(Return(10s));

    std::string runtimeId = "MyRid";

    testing::NiceMock<MockSampleProvider> mockSamplesProvider;

    EXPECT_CALL(mockSamplesProvider, GetSamples())
        .Times(AtLeast(1))
        .WillRepeatedly(
            [runtimeId]() {
                // process sample with empty callstack
                return std::make_unique<FakeSamples>(std::make_shared<Sample>(runtimeId.c_str()));
            });

    EXPECT_CALL(mockSamplesProvider, GetName())
        .Times(AtLeast(1))
        .WillRepeatedly(InvokeWithoutArgs([runtimeId] {
            return "MockedProvider";
        }));

    testing::NiceMock<MockExporter> mockExporter;
    EXPECT_CALL(mockExporter, Add(_)).Times(0);

    auto metricsSender = MockMetricsSender();
    auto threadsCpuManagerHelper = ThreadsCpuManagerHelper();

    auto collector = SamplesCollector(&mockConfiguration, &threadsCpuManagerHelper, &mockExporter, &metricsSender);

    collector.Register(&mockSamplesProvider);

    collector.Start();
    std::this_thread::sleep_for(100ms);
    collector.Stop();
}

TEST(SamplesCollectorTest, MustExportActualCollectionTime)
{
    const auto uploadInterval = 1s;
    // the threads may be scheduled late on a busy machine
    const auto slack = 800ms;
    auto [configuration, mockConfiguration] = CreateConfiguration();
    EXPECT_CALL(mockConfiguration, GetUploadInterval()).Times(1).WillOnce(Return(uploadInterval));

    std::vector<std::pair<ProfileTime, ProfileTime>> exports;
    auto [exporter, mockExporter] = CreateExporter();
    EXPECT_CALL(mockExporter, Add(_)).Times(AnyNumber());
    EXPECT_CALL(mockExporter, Export(_, _, _))
        .WillRepeatedly(Invoke([&exports](ProfileTime& start, ProfileTime& end, bool) {
            exports.emplace_back(start, end);
            return true;
        }));

    const std::string runtimeId = "MyRid";
    FakeSamplesProvider<ISamplesProvider> samplesProvider(runtimeId, 1);
    auto metricsSender = MockMetricsSender();
    auto threadsCpuManagerHelper = ThreadsCpuManagerHelper();

    auto collector = SamplesCollector(&mockConfiguration, &threadsCpuManagerHelper, &mockExporter, &metricsSender);
    collector.Register(&samplesProvider);

    const auto beforeStart = std::chrono::system_clock::now();
    collector.Start();
    const auto afterStart = std::chrono::system_clock::now();

    std::this_thread::sleep_for(3500ms);

    const auto beforeStop = std::chrono::system_clock::now();
    collector.Stop();
    const auto afterStop = std::chrono::system_clock::now();

    // at least 2 periodic exports, and the one at stop time
    ASSERT_GE(exports.size(), 3);

    ASSERT_GE(exports.front().first, beforeStart);
    ASSERT_LE(exports.front().first, afterStart);
    ASSERT_GE(exports.back().second, beforeStop);
    ASSERT_LE(exports.back().second, afterStop);

    for (std::size_t i = 1; i < exports.size(); i++)
    {
        // no gap and no overlap
        ASSERT_EQ(exports[i].first, exports[i - 1].second);
    }

    // the first interval is random and the last one is interrupted
    ASSERT_LE(exports.front().second - exports.front().first, uploadInterval + slack);
    for (std::size_t i = 1; i + 1 < exports.size(); i++)
    {
        const auto duration = exports[i].second - exports[i].first;
        ASSERT_GE(duration, uploadInterval - slack);
        ASSERT_LE(duration, uploadInterval + slack);
    }
}
