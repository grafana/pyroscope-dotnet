#include "PprofBuilder.h"

#include "gtest/gtest.h"

#include <array>
#include <chrono>
#include <initializer_list>
#include <map>
#include <string>

namespace
{
google::v1::Profile BuildProfileWithTraceContext(const TraceContext& traceContext)
{
    PprofBuilder builder({SampleValueType{"cpu", "nanoseconds", ProfileType::ProcessCpu, -1}});
    Sample sample{"runtime-id"};
    sample.SetTraceContext(traceContext);

    std::array<int64_t, 1> values{42};
    builder.AddSample(sample, values);

    ProfileTime start{};
    auto end = start + std::chrono::milliseconds{1};
    auto serialized = builder.Build(start, end);

    google::v1::Profile profile;
    EXPECT_TRUE(profile.ParseFromString(serialized));
    return profile;
}

google::v1::Profile BuildProfileWithFrames(std::initializer_list<FrameInfoView> frames)
{
    PprofBuilder builder({SampleValueType{"cpu", "nanoseconds", ProfileType::ProcessCpu, -1}});
    Sample sample{"runtime-id"};
    for (const auto& frame : frames)
    {
        sample.AddFrame(frame);
    }

    std::array<int64_t, 1> values{42};
    builder.AddSample(sample, values);

    ProfileTime start{};
    auto end = start + std::chrono::milliseconds{1};
    auto serialized = builder.Build(start, end);

    google::v1::Profile profile;
    EXPECT_TRUE(profile.ParseFromString(serialized));
    return profile;
}

std::map<std::string, std::string> GetStringLabels(const google::v1::Profile& profile, const google::v1::Sample& sample)
{
    std::map<std::string, std::string> labels;
    for (const auto& label : sample.label())
    {
        labels.emplace(profile.string_table(label.key()), profile.string_table(label.str()));
    }

    return labels;
}
}

TEST(PprofBuilderTest, AddSampleWithTraceContextEncodesTraceLabelsAsPprofStringLabels)
{
    auto profile = BuildProfileWithTraceContext(TraceContext{
        ._currentLocalRootSpanId = 0x0102030405060708,
        ._currentTraceIdHi = 0x1122334455667788,
        ._currentTraceIdLo = 0x99aabbccddeeff00,
    });

    ASSERT_EQ(profile.sample_size(), 1);
    auto labels = GetStringLabels(profile, profile.sample(0));

    auto spanId = labels.find("span_id");
    ASSERT_NE(spanId, labels.end());
    EXPECT_EQ(spanId->second, "0807060504030201");

    auto traceId = labels.find("trace_id");
    ASSERT_NE(traceId, labels.end());
    EXPECT_EQ(traceId->second, "887766554433221100ffeeddccbbaa99");
}

TEST(PprofBuilderTest, AddSampleWithoutLocalRootSpanIdDoesNotEmitTraceContextLabels)
{
    auto profile = BuildProfileWithTraceContext(TraceContext{
        ._currentLocalRootSpanId = 0,
        ._currentTraceIdHi = 0x1122334455667788,
        ._currentTraceIdLo = 0x99aabbccddeeff00,
    });

    ASSERT_EQ(profile.sample_size(), 1);
    auto labels = GetStringLabels(profile, profile.sample(0));

    EXPECT_EQ(labels.find("span_id"), labels.end());
    EXPECT_EQ(labels.find("trace_id"), labels.end());
}

TEST(PprofBuilderTest, FrameWithoutDebugInfoKeepsModuleNameAsFilename)
{
    auto profile = BuildProfileWithFrames({{"Shop", "Shop.Orders!OrderService.Hash", "", 0}});

    ASSERT_EQ(profile.function_size(), 1);
    const auto& function = profile.function(0);
    EXPECT_EQ(profile.string_table(function.filename()), "Shop");
    EXPECT_EQ(function.start_line(), 0);
}

TEST(PprofBuilderTest, FrameWithDebugInfoUsesSourceFileAndStartLine)
{
    auto profile = BuildProfileWithFrames({{"Shop", "Shop.Orders!OrderService.Hash", "/src/Shop/Orders/OrderService.cs", 12}});

    ASSERT_EQ(profile.function_size(), 1);
    const auto& function = profile.function(0);
    EXPECT_EQ(profile.string_table(function.filename()), "/src/Shop/Orders/OrderService.cs");
    EXPECT_EQ(function.start_line(), 12);
    // No line was resolved for this frame, so Line.line stays 0.
    ASSERT_EQ(profile.location(0).line_size(), 1);
    EXPECT_EQ(profile.location(0).line(0).line(), 0);
}

TEST(PprofBuilderTest, SameFunctionNameInDifferentSourceLocationsGetsSeparateLocations)
{
    // Overloads share a frame name but not a start line.
    auto profile = BuildProfileWithFrames({
        {"Shop", "Shop.Orders!OrderService.Hash", "/src/Shop/Orders/OrderService.cs", 12},
        {"Shop", "Shop.Orders!OrderService.Hash", "/src/Shop/Orders/OrderService.cs", 30},
        {"Shop", "Shop.Orders!OrderService.Hash", "/src/Shop/Orders/OrderService.cs", 12},
    });

    ASSERT_EQ(profile.location_size(), 2);
    ASSERT_EQ(profile.sample(0).location_id_size(), 3);
    EXPECT_EQ(profile.sample(0).location_id(0), profile.sample(0).location_id(2));
    EXPECT_NE(profile.sample(0).location_id(0), profile.sample(0).location_id(1));
}

TEST(PprofBuilderTest, SameFunctionNameInDifferentFilesGetsSeparateLocations)
{
    auto profile = BuildProfileWithFrames({
        {"Shop", "Shop!Handler.Run", "/src/Shop/Orders/Handler.cs", 5},
        {"Shop", "Shop!Handler.Run", "/src/Shop/Billing/Handler.cs", 5},
    });

    ASSERT_EQ(profile.location_size(), 2);
    ASSERT_EQ(profile.function_size(), 2);
    EXPECT_EQ(profile.string_table(profile.function(0).filename()), "/src/Shop/Orders/Handler.cs");
    EXPECT_EQ(profile.string_table(profile.function(1).filename()), "/src/Shop/Billing/Handler.cs");
}

TEST(PprofBuilderTest, SameFunctionNameInDifferentModulesWithoutDebugInfoGetsSeparateLocations)
{
    auto profile = BuildProfileWithFrames({
        {"Shop", "Shop!Handler.Run", "", 0},
        {"Shop.Plugins", "Shop!Handler.Run", "", 0},
    });

    ASSERT_EQ(profile.location_size(), 2);
}

TEST(PprofBuilderTest, LinesInOneFunctionShareTheFunctionButGetTheirOwnLocations)
{
    auto profile = BuildProfileWithFrames({
        {"Shop", "Shop.Orders!OrderService.Hash", "/src/Shop/Orders/OrderService.cs", 12, 14},
        {"Shop", "Shop.Orders!OrderService.Hash", "/src/Shop/Orders/OrderService.cs", 12, 17},
        {"Shop", "Shop.Orders!OrderService.Hash", "/src/Shop/Orders/OrderService.cs", 12, 14},
    });

    ASSERT_EQ(profile.function_size(), 1);
    ASSERT_EQ(profile.location_size(), 2);
    ASSERT_EQ(profile.sample(0).location_id_size(), 3);
    EXPECT_EQ(profile.sample(0).location_id(0), profile.sample(0).location_id(2));
    EXPECT_NE(profile.sample(0).location_id(0), profile.sample(0).location_id(1));

    const auto functionId = profile.function(0).id();
    EXPECT_EQ(profile.function(0).start_line(), 12);
    EXPECT_EQ(profile.location(0).line(0).function_id(), functionId);
    EXPECT_EQ(profile.location(1).line(0).function_id(), functionId);
    EXPECT_EQ(profile.location(0).line(0).line(), 14);
    EXPECT_EQ(profile.location(1).line(0).line(), 17);
}

TEST(PprofBuilderTest, FramesWithAndWithoutLineOfOneFunctionGetTheirOwnLocations)
{
    auto profile = BuildProfileWithFrames({
        {"Shop", "Shop.Orders!OrderService.Hash", "/src/Shop/Orders/OrderService.cs", 12, 0},
        {"Shop", "Shop.Orders!OrderService.Hash", "/src/Shop/Orders/OrderService.cs", 12, 14},
        {"Shop", "Shop.Orders!OrderService.Hash", "/src/Shop/Orders/OrderService.cs", 12, 0},
        {"Shop", "Shop.Orders!OrderService.Hash", "/src/Shop/Orders/OrderService.cs", 12, 14},
    });

    ASSERT_EQ(profile.function_size(), 1);
    ASSERT_EQ(profile.location_size(), 2);
    EXPECT_EQ(profile.location(0).line(0).line(), 0);
    EXPECT_EQ(profile.location(1).line(0).line(), 14);
    ASSERT_EQ(profile.sample(0).location_id_size(), 4);
    for (int i = 0; i < 4; ++i)
    {
        EXPECT_EQ(profile.sample(0).location_id(i), profile.location(i % 2).id());
    }
}
