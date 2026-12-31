// Unless explicitly stated otherwise all files in this repository are licensed under the Apache 2 License.
// This product includes software developed at Datadog (https://www.datadoghq.com/). Copyright 2022 Datadog, Inc.

#include "SamplesCollector.h"

#include "Callstack.h"
#include "Log.h"
#include "OpSysTools.h"
#include "SamplesEnumerator.h"

#include <algorithm>
#include <chrono>
#include <random>


using namespace std::chrono_literals;


template<typename Clock, typename Duration>
std::ostream &operator<<(std::ostream &stream,
                         const std::chrono::time_point<Clock, Duration> &time_point) {
    const time_t time = Clock::to_time_t(time_point);
    char buffer[32] = {};
    struct tm *tm_info = localtime(&time);
    auto millis = std::chrono::time_point_cast<std::chrono::milliseconds>(time_point);
    strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", tm_info);
    sprintf(buffer + strlen(buffer), ".%03d", millis.time_since_epoch() % 1000);
    return stream << buffer;
}

ProfileTime _time() {
    return std::chrono::time_point_cast<ProfileTime::duration>(std::chrono::system_clock::now());
}

// Profilers that start together must not upload together, so the first interval
// has a random length in (0, interval].
std::chrono::steady_clock::duration randomFirstInterval(std::chrono::nanoseconds interval)
{
    std::random_device random;
    auto length = std::chrono::nanoseconds(std::uniform_int_distribution<int64_t>(1, interval.count())(random));
    return std::chrono::duration_cast<std::chrono::steady_clock::duration>(length);
}


SamplesCollector::SamplesCollector(
    IConfiguration* configuration,
    IThreadsCpuManager* pThreadsCpuManager,
    IExporter* exporter,
    IMetricsSender* metricsSender) :
    _uploadInterval{configuration->GetUploadInterval()},
    _intervalStart{},
    _pThreadsCpuManager{pThreadsCpuManager},
    _metricsSender{metricsSender},
    _exporter{exporter},
    _cachedSample{std::make_shared<Sample>(0ns, std::string_view{}, Callstack::MaxFrames)}
{
}

void SamplesCollector::Register(ISamplesProvider* samplesProvider)
{
    _samplesProviders.push_front(std::make_pair(samplesProvider, 0));
}

std::size_t SamplesCollector::GetPendingSamplesCount() const
{
    std::size_t pending = 0;

    for (auto const& [provider, _] : _samplesProviders)
    {
        pending += provider->GetPendingSamplesCount();
    }

    for (auto const& [provider, _] : _batchedSamplesProviders)
    {
        pending += provider->GetPendingSamplesCount();
    }

    return pending;
}

void SamplesCollector::RegisterBatchedProvider(IBatchedSamplesProvider* batchedSamplesProvider)
{
    _batchedSamplesProviders.push_front(std::make_pair(batchedSamplesProvider, 0));
}

bool SamplesCollector::StartImpl()
{
    Log::Info("Starting the samples collector");
    _intervalStart = _time();
    _workerThread = std::thread([this]
        {
            OpSysTools::SetNativeThreadName(WorkerThreadName);
            SamplesWork();
        });
    _exporterThread = std::thread([this]
        {
            OpSysTools::SetNativeThreadName(ExporterThreadName);
            ExportWork();
        });
    return true;
}

bool SamplesCollector::StopImpl()
{
    Log::Info("Stopping the samples collector");

    _workerThreadPromise.set_value();
    _workerThread.join();

    _exporterThreadPromise.set_value();
    _exporterThread.join();

    // Export the leftover samples
    CollectSamples(_samplesProviders);
    ExportInterval(true);

    return true;
}

const char* SamplesCollector::GetName()
{
    return _serviceName;
}

void SamplesCollector::SamplesWork()
{
    _pThreadsCpuManager->Map(OpSysTools::GetThreadId(), WorkerThreadName);

    const auto future = _workerThreadPromise.get_future();

    while (future.wait_for(CollectingPeriod) == std::future_status::timeout)
    {
        CollectSamples(_samplesProviders);
    }
}

void SamplesCollector::ExportWork()
{
    _pThreadsCpuManager->Map(OpSysTools::GetThreadId(), ExporterThreadName);

    const auto future = _exporterThreadPromise.get_future();

    // Exports are paced by the steady clock. The wall clock only provides the
    // timestamps of the profiles, they are not aligned to the upload interval.
    auto nextExport = std::chrono::steady_clock::now() + randomFirstInterval(_uploadInterval);

    while (future.wait_until(nextExport) == std::future_status::timeout)
    {
        ExportInterval(false);

        nextExport += _uploadInterval;
        const auto now = std::chrono::steady_clock::now();
        if (nextExport < now)
        {
            // The export took too long, do not catch up.
            nextExport = now + _uploadInterval;
        }
    }
}

void SamplesCollector::ExportInterval(bool lastCall)
{
    // No sample can be added between the end of the interval and the export.
    std::lock_guard lock(_exportLock);

    const auto now = _time();
    auto startTime = _intervalStart;
    // If the wall clock was set back during the interval, its length is unknown.
    // The next interval must follow the new time all the same.
    auto endTime = std::max(startTime, now);
    _intervalStart = now;

    Export(startTime, endTime, lastCall);
}

void SamplesCollector::Export(ProfileTime &startTime, ProfileTime &endTime, bool lastCall)
{
    bool success = false;

    try
    {
        std::lock_guard lock(_exportLock);

        // batched samples are collected once just before export
        CollectSamples(_batchedSamplesProviders);

        Log::Debug("Collected samples per provider:");
        for (auto& samplesProvider : _samplesProviders)
        {
            auto name = samplesProvider.first->GetName();
            Log::Debug(name, " : ", samplesProvider.second);
            samplesProvider.second = 0;
        }
        for (auto& batchedSamplesProvider : _batchedSamplesProviders)
        {
            auto name = batchedSamplesProvider.first->GetName();
            Log::Debug(name, " : ", batchedSamplesProvider.second);
            batchedSamplesProvider.second = 0;
        }

        success = _exporter->Export(startTime, endTime, lastCall);
    }
    catch (std::exception const& ex)
    {
        SendHeartBeatMetric(false);
        Log::Error("An exception occurred during export: ", ex.what());
    }

    SendHeartBeatMetric(success);
    _pThreadsCpuManager->LogCpuTimes();
}

void SamplesCollector::CollectSamples(std::forward_list<std::pair<ISamplesProvider*, uint64_t>>& samplesProviders)
{
    for (auto& samplesProvider : samplesProviders)
    {
        try
        {
            std::lock_guard lock(_exportLock);

            auto samples = samplesProvider.first->GetSamples();
            samplesProvider.second += samples->size();

            while (samples->MoveNext(_cachedSample))
            {
                if (!_cachedSample->GetCallstack().empty())
                {
                    _exporter->Add(_cachedSample);
                }
            }
        }
        catch (std::exception const& ex)
        {
            Log::Error("An exception occurred while collecting samples: ", ex.what());
        }
    }
}

void SamplesCollector::SendHeartBeatMetric(bool success)
{
    if (_metricsSender != nullptr)
    {
        _metricsSender->Counter(SuccessfulExportsMetricName, 1, {{"success", success ? "1" : "0"}});
    }
}

void SamplesCollector::DrainSamples()
{
    std::lock_guard lock(_exportLock);

    for (auto& samplesProvider : _samplesProviders)
    {
        (void)samplesProvider.first->GetSamples();
    }

    for (auto& batchedSamplesProvider : _batchedSamplesProviders)
    {
        (void)batchedSamplesProvider.first->GetSamples();
    }
}
