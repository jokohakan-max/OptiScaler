#include "pch.h"
#include "ll_xell.h"
#include "../../GTXLabWaitOverlap.h"
#include "../../GTXLabCpuTrial.h"

#include <Util.h>
#include <magic_enum.hpp>
#include <proxies/XeLL_Proxy.h>
#include <nvapi/fakenvapi/log.h>
#include <wrl/client.h>
#include <misc/FrameLimit.h>
#include <chrono>
#include <algorithm>
#include <thread>

namespace
{
struct GtxSdkSample
{
    ULONGLONG cpu = 0, cycles = 0;

    bool read()
    {
        FILETIME created {}, exited {}, kernel {}, user {};
        const auto thread = GetCurrentThread();
        if (!GetThreadTimes(thread, &created, &exited, &kernel, &user) || !QueryThreadCycleTime(thread, &cycles))
            return false;

        auto ticks = [](const FILETIME& value) -> ULONGLONG {
            return (static_cast<ULONGLONG>(value.dwHighDateTime) << 32) | value.dwLowDateTime;
        };
        cpu = ticks(kernel) + ticks(user);
        return true;
    }
};
} // namespace

void XeLL::xell_sleep(uint32_t frame_id, bool fallback, bool inferred)
{
    // Retain existing low-latency and markers-only conditions.
    if (markers_only || (forced_mode && !is_enabled()))
        return;

    struct SleepStats
    {
        ULONGLONG reportMs = GetTickCount64();
        GTXLabWaitOverlap::Stats overlap;
        GTXLabCpuTrial::Totals trial;
        unsigned calls = 0;
        unsigned timed = 0, invalid = 0, inferredGaps = 0;
        uint32_t previousId = 0;
        ULONGLONG cycles = 0, cpuTicks = 0;
        double wallMs = 0.0;
        unsigned fallbackCalls = 0;
        unsigned inferredCalls = 0;
        unsigned longCalls = 0;
        unsigned zeroIntervalCalls = 0, cappedCalls = 0;
        double zeroIntervalMs = 0.0, cappedMs = 0.0;
        unsigned duplicates = 0;
        unsigned failures = 0;
        unsigned invalidRetriesSuppressed = 0;
        unsigned cappedRetriesSuppressed = 0;
        uint64_t retryRequestedUs = 0, retryQueuedUs = 0;
        unsigned extendedRetries = 0;
        int firstFailure = 0, lastFailure = 0;
        double totalMs = 0.0;
        double maxMs = 0.0;
    };
    // Calls can originate from different game threads. Keep diagnostic accumulators thread-local.
    static thread_local SleepStats stats;
    struct RetryPace
    {
        const XeLL* owner = nullptr;
        uint64_t ticket = 0;
        uint32_t interval = 0;
        unsigned strikes = 0;
        std::chrono::steady_clock::time_point last {};
    };
    static thread_local RetryPace pace;
    const auto intervalUs = last_minimum_interval_us.load(std::memory_order_relaxed);
    auto& cfg = *Config::Instance();
    const bool uncappedByOpti = FrameLimit::targetFps() <= 0.0f;
    const bool deduplicate = forced_mode && frame_id != 0 && intervalUs == 0 && uncappedByOpti &&
                             cfg.GTXLabXeLLDeduplicateSleep.value_or_default();

    // Reflex has no explicit sleep frame ID; our inferred ID can remain stale across transitions.
    // Probe a rejected inferred ID after 100 ms. On long loading intervals
    // back off progressively, without altering waits on valid frame IDs.
    // Only suppress repeats of an SDK-rejected ID. For short game pacing intervals,
    // replace the rejected wait with a bounded software wait, never skip a successful SDK wait.
    const bool cappedGuard = intervalUs > 0 && intervalUs <= 10000 && uncappedByOpti &&
                             cfg.GTXLabXeLLCappedInvalidRetryGuard.value_or_default();
    const bool guard = forced_mode && inferred && !fallback && frame_id != 0 && uncappedByOpti &&
                       (intervalUs == 0 || cappedGuard) && cfg.GTXLabXeLLInvalidRetryGuard.value_or_default();
    const auto invalidTicket = _invalidInferredRetry.load(std::memory_order_relaxed);
    const bool retryPacing = guard && cappedGuard && cfg.GTXLabXeLLRetryPacing.value_or_default();
    const bool sameId = guard && invalidTicket && static_cast<uint32_t>(invalidTicket >> 32) == frame_id;
    // On uncapped transitions a stale inferred ID can be rejected for
    // seconds. Back off only after two SDK rejections on the same thread,
    // just as for short capped intervals. A new ID immediately probes XeLL.
    const bool trackRetry = retryPacing || (guard && intervalUs == 0);
    const bool samePace = trackRetry && sameId && pace.owner == this && pace.ticket == invalidTicket &&
                          pace.interval == intervalUs;
    const auto age = sameId ? static_cast<uint32_t>(GetTickCount() - static_cast<uint32_t>(invalidTicket)) : 0u;
    // A capped loading transition can repeat one rejected inferred ID
    // for many seconds. Only extend the final backoff after six identical
    // failures. New simulation IDs, context resets and mode changes clear
    // the ticket. Preserve every uncapped retry and capped pacing remainder.
    const bool staleCapped = samePace && retryPacing && pace.strikes >= 6;
    const unsigned backoff = !samePace || pace.strikes < 2 ? 100u : pace.strikes < 4 ? 400u :
                             staleCapped ? 1600u : 800u;
    const bool suppressInvalidRetry = sameId && age < backoff;

    if (suppressInvalidRetry)
    {
        ++stats.invalidRetriesSuppressed;
        if (cappedGuard && last_minimum_interval_us.load(std::memory_order_relaxed) == intervalUs &&
            _invalidInferredRetry.load(std::memory_order_relaxed) == invalidTicket)
        {
            ++stats.cappedRetriesSuppressed;
            // Pay only the remainder of the minimum interval after work already
            // completed on this thread. Never shorten a successful XeLL wait.
            uint32_t waitUs = intervalUs;
            if (samePace)
            {
                const auto elapsed = std::chrono::steady_clock::now() - pace.last;
                const auto workUs = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
                if (workUs > 0)
                    waitUs = workUs >= intervalUs ? 0u : intervalUs - static_cast<uint32_t>(workUs);
                if (age >= 100)
                    ++stats.extendedRetries;
            }
            // A simulation marker or pacing change can race the retry.
            // Never sleep on a ticket invalidated while computing its remainder.
            if (waitUs && (_invalidInferredRetry.load(std::memory_order_relaxed) != invalidTicket ||
                           last_minimum_interval_us.load(std::memory_order_relaxed) != intervalUs))
                waitUs = 0;
            if (waitUs)
                std::this_thread::sleep_for(std::chrono::microseconds(waitUs));
            if (retryPacing)
            {
                pace = { this, invalidTicket, intervalUs, samePace ? pace.strikes : 0u, std::chrono::steady_clock::now() };
                stats.retryRequestedUs += intervalUs;
                stats.retryQueuedUs += waitUs;
            }
        }
    }
    else if (deduplicate && _lastSuccessfulSleepFrame.load(std::memory_order_relaxed) == frame_id)
    {
        ++stats.duplicates;
    }
    else
    {
        LOG_TRACE_LOWLATENCY("Sleeping with frame_id: {}", frame_id);
        // Retain the SDK's pacing decision and measure only one call in
        // eight. Thread times are coarse 100 ns units. Cycles are independent.
        static thread_local unsigned phase = 0;
        const bool eligible = forced_mode && inferred && !fallback && !intervalUs && uncappedByOpti && frame_id;
        if (eligible)
        {
            if (stats.previousId && stats.previousId + 1u != frame_id)
                ++stats.inferredGaps;
            stats.previousId = frame_id;
        }
        else
            stats.previousId = 0;

        const bool sample = eligible && (++phase & 7u) == 0;
        // Take at most one available recording marker per eligible call.
        // Keep COM work and both fence probes outside the SDK wall clock.
        GTXLabWaitOverlap::Sample overlap;
        if (eligible)
            overlap.Begin(stats.overlap);
        // The normal launcher never starts the timer. A separate test
        // launcher allows a bounded, sparse comparison against unchanged
        // calls. The old overlap probe always brackets only the SDK call.
        static thread_local GTXLabCpuTrial::Policy policy;
        // No extra timer is used by normal SFSE launches. A fresh marker
        // labels the fixed-MFG mode for high-mode trials. Reset at mode changes.
        const bool highEnabled = GTXLabCpuTrial::HighEnabled();
        if ((GTXLabCpuTrial::Enabled() || highEnabled) && overlap.interpolations)
        {
            if (policy.mode != overlap.interpolations)
                LOG_INFO("GTXLab high-MFG latency trial mode: multiplier={}", overlap.interpolations + 1);
            policy.SelectMode(overlap.interpolations);
        }
        const bool experiment = !policy.disabled &&
            ((GTXLabCpuTrial::Enabled() && policy.mode == 3) ||
             (highEnabled && policy.highMode));
        unsigned group = 0;
        double timerMs = 0.0;
        GtxSdkSample trialStart, trialEnd;
        bool readTrial = false;
        const bool trialReady = experiment && policy.Candidate(frame_id, eligible, GTXLabCpuTrial::Clock::now());
        if (trialReady &&
            overlap.fence && overlap.interpolations == policy.mode &&
            overlap.before != UINT64_MAX && overlap.before < overlap.value)
        {
            group = policy.Choose(true, GTXLabCpuTrial::Foreground());
            readTrial = group && trialStart.read();
            if (group && !readTrial)
            {
                policy.disabled = true;
                ++stats.trial.stopped;
                group = 0;
            }
            if (group == 2)
            {
                timerMs = GTXLabCpuTrial::YieldCpu(policy.delayUs);
                overlap.before = overlap.fence->GetCompletedValue();
            }
        }
        else if (trialReady && overlap.fence && policy.highMode)
            policy.ResetSeries();
        GtxSdkSample before, after;
        const bool shareControl = sample && group == 1 && readTrial;
        if (shareControl)
            before = trialStart;
        const bool measured = sample && (shareControl || before.read());
        const auto start = std::chrono::steady_clock::now();
        const auto result = o_xellSleep(xell_context, frame_id);
        const auto elapsed =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        const bool haveAfter = measured && result == XELL_RESULT_SUCCESS && after.read();
        if (sample)
        {
            if (haveAfter && after.cpu >= before.cpu &&
                after.cycles >= before.cycles)
            {
                ++stats.timed;
                stats.wallMs += elapsed;
                stats.cycles += after.cycles - before.cycles;
                stats.cpuTicks += after.cpu - before.cpu;
            }
            else
                ++stats.invalid;
        }
        overlap.End(stats.overlap, result == XELL_RESULT_SUCCESS, elapsed);
        if (experiment)
        {
            auto& trial = stats.trial;
            policy.Finish(trial, group, timerMs, elapsed, result == XELL_RESULT_SUCCESS,
                          GTXLabCpuTrial::Clock::now());
            if (sample && haveAfter)
                trialEnd = after;
            const bool valid = readTrial && !policy.disabled && (sample ? haveAfter : trialEnd.read()) &&
                               trialEnd.cpu >= trialStart.cpu && trialEnd.cycles >= trialStart.cycles;
            policy.Feedback(trial, group, elapsed + timerMs,
                            valid ? static_cast<double>(trialEnd.cycles - trialStart.cycles) : 0.0, valid);
            if (valid)
            {
                const double cpu = (trialEnd.cpu - trialStart.cpu) / 10000.0;
                if (group == 1)
                {
                    ++trial.controlReadings;
                    trial.controlCpuMs += cpu;
                }
                else
                {
                    ++trial.testReadings;
                    trial.testCpuMs += cpu;
                }
            }
        }
        ++stats.calls;
        if (intervalUs == 0)
        {
            ++stats.zeroIntervalCalls;
            stats.zeroIntervalMs += elapsed;
        }
        else
        {
            ++stats.cappedCalls;
            stats.cappedMs += elapsed;
        }
        if (inferred)
            ++stats.inferredCalls;
        if (elapsed >= 20.0)
            ++stats.longCalls;
        if (fallback)
            ++stats.fallbackCalls;
        stats.totalMs += elapsed;
        stats.maxMs = std::max(stats.maxMs, elapsed);
        if (result == XELL_RESULT_SUCCESS)
        {
            _lastSuccessfulSleepFrame.store(frame_id, std::memory_order_relaxed);
            if (inferred && invalidTicket != 0)
            {
                auto prior = invalidTicket;
                _invalidInferredRetry.compare_exchange_strong(prior, 0, std::memory_order_relaxed);
            }
        }
        else
        {
            if (guard && result == XELL_RESULT_ERROR_INVALID_ARGUMENT)
            {
                const auto ticket = (static_cast<uint64_t>(frame_id) << 32) | GetTickCount();
                _invalidInferredRetry.store(ticket, std::memory_order_relaxed);
                if (trackRetry)
                {
                    const unsigned strikes = samePace ? (std::min)(pace.strikes + 1u, 6u) : 1u;
                    pace = { this, ticket, intervalUs, strikes, std::chrono::steady_clock::now() };
                }
            }
            _lastSuccessfulSleepFrame.store(UINT64_MAX, std::memory_order_relaxed);
            if (stats.failures == 0)
            {
                stats.firstFailure = static_cast<int>(result);
                LOG_INFO("GTXLab XeLL failed call: result={} requested={} simulation={} sleep_last={} fallback={}",
                         static_cast<int>(result), frame_id, simulation_start_last_id.load(), sleep_last_id.load(), fallback);
            }
            stats.lastFailure = static_cast<int>(result);
            ++stats.failures;
        }
    }

    const auto now = GetTickCount64();
    if (now - stats.reportMs >= 5000)
    {
        LOG_INFO("GTXLab XeLL sleep stats: calls={} fallback={} duplicate_skips={} failures={} avg_ms={:.3f} max_ms={:.3f} dedup={}",
                 stats.calls, stats.fallbackCalls, stats.duplicates, stats.failures,
                 stats.calls != 0 ? stats.totalMs / stats.calls : 0.0, stats.maxMs, deduplicate);
        LOG_INFO("GTXLab XeLL pacing detail: interval_us={} inferred={} long20ms={} total_ms={:.3f} thread={} forced={}",
                 intervalUs, stats.inferredCalls, stats.longCalls, stats.totalMs, GetCurrentThreadId(), forced_mode);
        // A pacing mode may change within the reporting window. Attribute
        // each SDK wait to the interval observed at its own call, not the last one.
        LOG_INFO("GTXLab XeLL wait attribution: thread={} zero_calls={} zero_total_ms={:.3f} nonzero_calls={} nonzero_total_ms={:.3f} window_ms={}",
                 GetCurrentThreadId(), stats.zeroIntervalCalls, stats.zeroIntervalMs,
                 stats.cappedCalls, stats.cappedMs, now - stats.reportMs);
        const auto& trial = stats.trial;
        if (trial.controls || trial.tests || trial.stopped)
            LOG_INFO("GTXLab CPU trial: controls={} original_ms={:.3f} tests={} combined_ms={:.3f} timer_ms={:.3f} stopped={} original_reads={} original_cpu_ms={:.3f} test_reads={} test_cpu_ms={:.3f}",
                     trial.controls, trial.controlMs, trial.tests, trial.testMs, trial.timerMs, trial.stopped,
                     trial.controlReadings, trial.controlCpuMs, trial.testReadings, trial.testCpuMs);
        const auto& overlap = stats.overlap;
        if (overlap.ready || overlap.during || overlap.pending || overlap.rejected)
            LOG_INFO("GTXLab wait overlap: thread={} ready_before={} reached_during={} pending_after={} rejected={} during_ms={:.3f} pending_ms={:.3f}",
                     GetCurrentThreadId(), overlap.ready, overlap.during, overlap.pending, overlap.rejected,
                     overlap.duringMs, overlap.pendingMs);
        if (stats.timed || stats.invalid || stats.inferredGaps)
            LOG_INFO("GTXLab V1.7 XeLL sync: thread={} timed={} wall_ms={:.3f} cpu_ms={:.3f} cycles={} invalid={} inferred_gaps={}",
                     GetCurrentThreadId(), stats.timed, stats.wallMs, stats.cpuTicks / 10000.0, stats.cycles,
                     stats.invalid, stats.inferredGaps);
        if (stats.failures != 0)
            LOG_INFO("GTXLab XeLL failure codes: first={} last={} count={} frame={} forced={} interval_us={}",
                     stats.firstFailure, stats.lastFailure, stats.failures, frame_id, forced_mode,
                     intervalUs);
        if (stats.invalidRetriesSuppressed)
            LOG_INFO("GTXLab XeLL invalid retry guard: suppressed={} last_frame={}",
                     stats.invalidRetriesSuppressed, frame_id);
        if (stats.cappedRetriesSuppressed)
            LOG_INFO("GTXLab XeLL capped retry guard: suppressed={} interval_us={}",
                     stats.cappedRetriesSuppressed, intervalUs);
        if (stats.retryRequestedUs)
            LOG_INFO("GTXLab XeLL fallback pacing: full_us={} requested_us={} extended_retries={}",
                     stats.retryRequestedUs, stats.retryQueuedUs, stats.extendedRetries);
        stats = SleepStats {};
    }
}

void XeLL::add_marker(uint32_t frame_id, xell_latency_marker_type_t marker)
{
    if (markers_only || !forced_mode || is_enabled())
        o_xellAddMarkerData(xell_context, frame_id, marker);
}

bool XeLL::init(IUnknown* pDevice)
{
    if (!pDevice)
    {
        LOG_ERROR("Invalid pointer");
        return false;
    }

    if (!o_xellD3D12CreateContext)
    {
        return false;
    }

    if (GTXLabCpuTrial::Enabled() || GTXLabCpuTrial::HighEnabled())
        LOG_INFO("GTXLab CPU trial requested (experimental, fixed MFG progress markers; high={})",
                 GTXLabCpuTrial::HighEnabled());

    // Match the ReShade layer used by Streamline and the frame-generation queues.
    Microsoft::WRL::ComPtr<IUnknown> originalDevice;
    if (reshadeModule == nullptr)
        originalDevice.Attach(Util::GetReShadeOriginal(pDevice));

    auto device = originalDevice != nullptr ? originalDevice.Get() : pDevice;
    HRESULT hr = device->QueryInterface(__uuidof(ID3D12Device), reinterpret_cast<void**>(&dx12_device));
    if (hr != S_OK)
        return false;

    if (originalDevice != nullptr)
        LOG_DEBUG("Unwrapped ReShade device: {:X} -> {:X}", (size_t) pDevice, (size_t) dx12_device);

    // Created as OptiScaler's own, it goes straight to the real XeLL. Opti's XeFG gets it too.
    auto result = InputXeLL::D3D12CreateLocalContext(dx12_device, (InputXeLL::xell_input_handle_t*) &xell_context) ==
                  XELL_RESULT_SUCCESS;

    if (!result)
    {
        dx12_device->Release();
        dx12_device = nullptr;
    }

    return result;
}

void XeLL::deinit()
{
    _lastSuccessfulSleepFrame.store(UINT64_MAX, std::memory_order_relaxed);
    _invalidInferredRetry.store(0, std::memory_order_relaxed);
    simulation_start_last_id.store(0);
    sleep_last_id.store(0);
    o_xellDestroyContext(xell_context);

    // Held while the context lives
    if (dx12_device != nullptr)
    {
        dx12_device->Release();
        dx12_device = nullptr;
    }

    LOG_INFO("XeLL deinitialized");
}

void* XeLL::get_tech_context() { return xell_context; }

void XeLL::get_sleep_status(SleepParams* sleep_params)
{
    xell_sleep_params_t xell_sleep_params {};
    auto result = o_xellGetSleepMode(xell_context, &xell_sleep_params) == XELL_RESULT_SUCCESS;

    sleep_params->low_latency_enabled = xell_sleep_params.bLowLatencyMode;
    sleep_params->fullscreen_vrr = true;
    sleep_params->control_panel_vsync_override = false;
}

void XeLL::set_sleep_mode(SleepMode* sleep_mode)
{
    xell_sleep_params_t xell_sleep_params {};

    low_latency_enabled = sleep_mode->low_latency_enabled;

    // Always report XeLL as enabled when XeFG is enabled
    if (forced_mode)
        xell_sleep_params.bLowLatencyMode = true;
    else
        xell_sleep_params.bLowLatencyMode = is_enabled();

    xell_sleep_params.minimumIntervalUs = sleep_mode->minimum_interval_us;
    xell_sleep_params.bLowLatencyBoost = sleep_mode->low_latency_boost;

    // With ForceXeLL we have FG enabled but not actually working
    // but their FPS limit thinks that the FG is working
    if (Config::Instance()->ForceXeLL.value_or_default())
        xell_sleep_params.minimumIntervalUs /= 2;

    // Opt-in diagnostic: isolate the exact 6 ms interval seen in the V0.7X1 report.
    // Keep the SDK sleep, low-latency mode, boost, markers and FG context intact.
    // Never override an OptiScaler frame limit or a different game interval.
    const auto requestedInterval = xell_sleep_params.minimumIntervalUs;
    const bool uncappedProbe = Config::Instance()->GTXLabXeLLUncappedProbe.value_or_default() && forced_mode &&
                               requestedInterval == 6000 && FrameLimit::targetFps() <= 0.0f;
    if (uncappedProbe)
        xell_sleep_params.minimumIntervalUs = 0;

    if (xell_sleep_params.bLowLatencyMode != last_low_latency_mode ||
        xell_sleep_params.minimumIntervalUs != last_minimum_interval_us ||
        xell_sleep_params.bLowLatencyBoost != last_low_latency_boost)
    {
        const auto result = o_xellSetSleepMode(xell_context, &xell_sleep_params);
        if (result == XELL_RESULT_SUCCESS)
        {
            _lastSuccessfulSleepFrame.store(UINT64_MAX, std::memory_order_relaxed);
            _invalidInferredRetry.store(0, std::memory_order_relaxed);
            last_low_latency_mode = xell_sleep_params.bLowLatencyMode;
            last_minimum_interval_us = xell_sleep_params.minimumIntervalUs;
            last_low_latency_boost = xell_sleep_params.bLowLatencyBoost;
            LOG_INFO("GTXLab XeLL sleep mode: enabled={} interval_us={} boost={}",
                     last_low_latency_mode, last_minimum_interval_us.load(), last_low_latency_boost);
            LOG_INFO("GTXLab XeLL interval probe: requested_us={} applied_us={} active={} configured={} forced={} opti_cap={:.2f}",
                     requestedInterval, last_minimum_interval_us.load(), uncappedProbe,
                     Config::Instance()->GTXLabXeLLUncappedProbe.value_or_default(), forced_mode, FrameLimit::targetFps());
        }
        else
        {
            // Do not mark a failed update as applied; a later update can retry it.
            LOG_WARN("GTXLab XeLL sleep mode update failed: {}", static_cast<int>(result));
        }
    }
}

void XeLL::set_marker(IUnknown* pDevice, const MarkerParams& marker_params)
{
    if (!pDevice)
    {
        LOG_ERROR("Invalid pointer");
        return;
    }

    // XeLL frame ids are uint64_t
    auto frame_id = (uint32_t) marker_params.frame_id;

    switch (marker_params.marker_type)
    {
    case MarkerType::SIMULATION_START:
        // On healthy frames avoid writing the retry ticket on both sides
        // of the marker. Keep capped, uncapped and fallback waits intact.
        if (simulation_start_last_id.exchange(marker_params.frame_id) != marker_params.frame_id &&
            _invalidInferredRetry.load(std::memory_order_relaxed) != 0)
            _invalidInferredRetry.store(0, std::memory_order_relaxed);

        // Call sleep just before simulation start if sleep isn't getting called
        if (sleep_last_id.load() + 10 < marker_params.frame_id)
            xell_sleep(frame_id, true);

        add_marker(frame_id, XELL_SIMULATION_START);
        break;
    case MarkerType::SIMULATION_END:
        add_marker(frame_id, XELL_SIMULATION_END);
        break;
    case MarkerType::RENDERSUBMIT_START:
        add_marker(frame_id, XELL_RENDERSUBMIT_START);
        break;
    case MarkerType::RENDERSUBMIT_END:
        add_marker(frame_id, XELL_RENDERSUBMIT_END);
        break;
    case MarkerType::PRESENT_START:
        add_marker(frame_id, XELL_PRESENT_START);
        break;
    case MarkerType::PRESENT_END:
        add_marker(frame_id, XELL_PRESENT_END);
        break;
    // case MarkerType::INPUT_SAMPLE:
    //     add_marker(marker_params.frame_id, XELL_INPUT_SAMPLE);
    // break;
    default:
        break;
    }
}

void XeLL::set_async_marker(IUnknown* pCommandQueue, const MarkerParams& marker_params)
{
    // The command queue isn't needed, XeLL inputs without an app queue send these too

    // XeLL frame ids are uint64_t
    auto frame_id = (uint32_t) marker_params.frame_id;

    switch (marker_params.marker_type)
    {
    case MarkerType::OUT_OF_BAND_RENDERSUBMIT_START:
        add_marker(frame_id, (xell_latency_marker_type_t) 80860000);
        break;
    case MarkerType::OUT_OF_BAND_RENDERSUBMIT_END:
        add_marker(frame_id, (xell_latency_marker_type_t) 80860001);
        break;
    default:
        break;
    }
}

void XeLL::sleep(std::optional<uint32_t> frame_id)
{
    const bool inferred = !frame_id.has_value();
    // value_or evaluates its fallback even for explicit tokens.
    const auto requested = inferred ? static_cast<uint32_t>(simulation_start_last_id.load() + 1) : *frame_id;
    sleep_last_id.store(requested);
    xell_sleep(requested, false, inferred);
}

xell_result_t XeLL::xellGetFramesReports(xell_frame_report_t* outdata) const
{
    if (!o_xellGetFramesReports)
        return XELL_RESULT_ERROR_UNKNOWN;

    return o_xellGetFramesReports(xell_context, outdata);
}
