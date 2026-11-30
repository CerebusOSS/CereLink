///////////////////////////////////////////////////////////////////////////////////////////////////
/// @file   clock_sync.cpp
/// @author CereLink Development Team
/// @date   2025-02-18
///
/// @brief  Implementation of ClockSync offset estimator (probes-only with asymmetry correction)
///
///////////////////////////////////////////////////////////////////////////////////////////////////

#include "cbdev/clock_sync.h"
#include <algorithm>
#include <cmath>
#include <numeric>
#include <vector>

namespace cbdev {

namespace {

inline int64_t to_ns(ClockSync::time_point tp) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        tp.time_since_epoch()).count();
}

inline ClockSync::time_point from_ns(int64_t ns) {
    return ClockSync::time_point(std::chrono::nanoseconds(ns));
}

} // anonymous namespace

ClockSync::ClockSync()
    : m_config{} {}

ClockSync::ClockSync(Config config)
    : m_config(std::move(config)) {}

void ClockSync::addProbeSample(time_point t1_local, uint64_t t3_device_ns, time_point t4_local) {
    std::lock_guard<std::mutex> lock(m_mutex);

    const int64_t t1_ns = to_ns(t1_local);
    const int64_t t4_ns = to_ns(t4_local);
    const int64_t rtt_ns = t4_ns - t1_ns;

    // offset = T3 - T1 - α * RTT
    const int64_t offset_ns = static_cast<int64_t>(t3_device_ns) - t1_ns
        - static_cast<int64_t>(std::round(m_config.forward_delay_fraction * rtt_ns));
    addSample(offset_ns, rtt_ns, t4_local, false);
}

void ClockSync::addFourTimestampSample(time_point t1_local, uint64_t t2_device_ns,
                                       uint64_t t3_device_ns, time_point t4_local) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const int64_t t1_ns = to_ns(t1_local);
    const int64_t t4_ns = to_ns(t4_local);
    const int64_t t2_ns = static_cast<int64_t>(t2_device_ns);
    const int64_t t3_ns = static_cast<int64_t>(t3_device_ns);
    // Halve each difference before adding: the device and host epochs can differ by ~1.8e18 ns.
    const int64_t offset_ns = (t2_ns - t1_ns) / 2 + (t3_ns - t4_ns) / 2;
    const int64_t rtt_ns = (t4_ns - t1_ns) - (t3_ns - t2_ns);
    addSample(offset_ns, rtt_ns, t4_local, true);
}

void ClockSync::addSample(int64_t offset_ns, int64_t rtt_ns, time_point when, bool four_timestamp) {
    // Detect device clock wrap (e.g., nPlayServer file loop).  If the new
    // offset differs from the current estimate by more than 1 second, the
    // device clock has jumped and all old probes are stale.
    if (m_current_offset_ns) {
        const int64_t drift = offset_ns - *m_current_offset_ns;
        if (std::abs(drift) > 1'000'000'000LL) {
            // Device clock jumped (e.g. nPlay file loop) — old estimate is
            // stale.  Drop history and force an immediate re-acquire so the
            // commit discipline doesn't lag the jump.
            m_probe_samples.clear();
            m_current_offset_ns = std::nullopt;
            resetDiscipline();
        }
    }

    ProbeSample sample;
    sample.offset_ns = offset_ns;
    sample.rtt_ns = rtt_ns;
    sample.when = when;
    sample.four_timestamp = four_timestamp;

    m_probe_samples.push_back(sample);

    // Cap the number of stored probes
    while (m_probe_samples.size() > m_config.max_probe_samples) {
        m_probe_samples.pop_front();
    }

    pruneExpired(when);
    recomputeEstimate();
}

void ClockSync::reset() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_probe_samples.clear();
    m_data_samples.clear();
    m_data_floor_ns = std::nullopt;
    m_data_spread_ns = std::nullopt;
    m_current_offset_ns = std::nullopt;
    m_current_uncertainty_ns = std::nullopt;
    m_offset_anchor_ns = 0;
    m_current_slope = 0.0;
    resetDiscipline();
    m_committed_from_external = false;
}

std::optional<ClockSync::time_point> ClockSync::toLocalTime(uint64_t device_time_ns) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_current_offset_ns)
        return std::nullopt;
    int64_t offset_ns = *m_current_offset_ns;
    if (m_current_slope != 0.0) {
        const int64_t max_extrap_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            m_config.max_probe_age).count();
        const double approx_dt = static_cast<double>(
            static_cast<int64_t>(device_time_ns) - offset_ns - m_offset_anchor_ns) /
            (1.0 + m_current_slope);
        const int64_t dt = std::clamp(
            static_cast<int64_t>(std::llround(approx_dt)), -max_extrap_ns, max_extrap_ns);
        offset_ns += static_cast<int64_t>(std::llround(m_current_slope * static_cast<double>(dt)));
    }
    return from_ns(static_cast<int64_t>(device_time_ns) - offset_ns);
}

std::optional<uint64_t> ClockSync::toDeviceTime(time_point local_time) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_current_offset_ns)
        return std::nullopt;
    const int64_t local_ns = to_ns(local_time);
    int64_t offset_ns = *m_current_offset_ns;
    if (m_current_slope != 0.0) {
        const int64_t max_extrap_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            m_config.max_probe_age).count();
        const int64_t dt = std::clamp(local_ns - m_offset_anchor_ns, -max_extrap_ns, max_extrap_ns);
        offset_ns += static_cast<int64_t>(std::llround(m_current_slope * static_cast<double>(dt)));
    }
    return static_cast<uint64_t>(local_ns + offset_ns);
}

bool ClockSync::hasSyncData() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_current_offset_ns.has_value();
}

std::optional<int64_t> ClockSync::getOffsetNs() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_current_offset_ns;
}

std::optional<int64_t> ClockSync::getInternalOffsetNs() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return computeInternalEstimate().offset_ns;
}

std::optional<int64_t> ClockSync::getUncertaintyNs() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_current_uncertainty_ns;
}

uint64_t ClockSync::syncEpoch() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_sync_epoch;
}

void ClockSync::setExternalOffset(std::optional<int64_t> offset_ns,
                                   std::optional<int64_t> uncertainty_ns) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_external_offset_ns = offset_ns;
    m_external_uncertainty_ns = uncertainty_ns;
    // Re-evaluate: recomputeEstimate() adopts the external offset only when it
    // is sanity-consistent with internal evidence, and reverts to the internal
    // estimate when cleared or when the external offset is implausible.
    recomputeEstimate();
}

bool ClockSync::probesAreReliable() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return probeSpreadOk();
}

void ClockSync::addDataPacketSample(const uint64_t device_time_ns, const time_point recv_local) {
    std::lock_guard<std::mutex> lock(m_mutex);

    const int64_t recv_ns = to_ns(recv_local);
    // raw_offset = device_time - recv_time = true_offset - one_way_delay.
    // The maximum raw_offset (minimum one-way delay) is closest to the
    // true offset, regardless of clock epoch.
    const int64_t offset_ns = static_cast<int64_t>(device_time_ns) - recv_ns;

    // Detect clock jumps (same logic as addProbeSample)
    if (m_current_offset_ns && std::abs(offset_ns - *m_current_offset_ns) > 1'000'000'000LL) {
        m_data_samples.clear();
        m_data_floor_ns = std::nullopt;
        m_data_spread_ns = std::nullopt;
        m_current_offset_ns = std::nullopt;  // re-acquire immediately past a jump
        resetDiscipline();
    }

    DataSample ds;
    ds.offset_ns = offset_ns;
    ds.when = recv_local;
    m_data_samples.push_back(ds);

    constexpr size_t MAX_DATA_SAMPLES = 320;
    while (m_data_samples.size() > MAX_DATA_SAMPLES) {
        m_data_samples.pop_front();
    }

    // Prune old entries
    const auto cutoff = recv_local - m_config.max_probe_age;
    while (!m_data_samples.empty() && m_data_samples.front().when < cutoff) {
        m_data_samples.pop_front();
    }

    // Compute fallback offset: max raw_offset with gap-based glitch
    // rejection, plus a small correction for residual network delay.
    // Recomputed from the current window each time (no permanent floor).
    if (!m_data_samples.empty()) {
        constexpr int64_t ONE_WAY_DELAY_ESTIMATE_NS = 700'000;  // 0.7 ms
        constexpr int64_t DATA_GAP_THRESHOLD_NS = 5'000'000;    // 5 ms

        // Sort offsets to find the glitch-filtered max.
        std::vector<int64_t> offsets;
        offsets.reserve(m_data_samples.size());
        for (const auto& s : m_data_samples)
            offsets.push_back(s.offset_ns);
        std::sort(offsets.begin(), offsets.end());

        // Strip isolated upward outliers (same gap logic as probes).
        size_t top = offsets.size();
        while (top > 1) {
            if (offsets[top - 1] - offsets[top - 2] > DATA_GAP_THRESHOLD_NS)
                --top;
            else
                break;
        }

        m_data_floor_ns = offsets[top - 1] + ONE_WAY_DELAY_ESTIMATE_NS;
        // Spread of the glitch-filtered set, so the reported uncertainty can
        // reflect how much the samples actually disagree instead of a constant.
        m_data_spread_ns = offsets[top - 1] - offsets[0];
    }

    recomputeEstimate();
}

ClockSync::InternalEstimate ClockSync::computeInternalEstimate() const {
    // Glitch-filtered max-offset probe pick (least-queued probe).  Returns
    // {offset, uncertainty=rtt/2} for the selected probe.
    // Four-timestamp exchanges: the drift-corrected median over the whole window.  The device's
    // receive and send times are both exact, so a sample's error is half the difference between
    // its request and reply path delays, which queuing can push either way.  The median is
    // robust to that; on a Mac mini against a gPTP reference it stayed within 4-8 us of the truth
    // where single samples scattered by 8-25 us.  Uncertainty: half the shortest delay, which
    // bounds the error of the best single exchange.
    const auto medianFourTimestamp = [this]() -> InternalEstimate {
        const double slope = driftSlope();
        const int64_t t_last = to_ns(m_probe_samples.back().when);
        struct FourTsEntry {
            int64_t offset_ns;
            int64_t rtt_ns;
        };
        std::vector<FourTsEntry> entries;
        entries.reserve(m_probe_samples.size());
        int64_t rtt_min = INT64_MAX;
        for (const auto& p : m_probe_samples) {
            if (!p.four_timestamp) continue;
            entries.push_back({
                p.offset_ns + static_cast<int64_t>(std::llround(
                    slope * static_cast<double>(t_last - to_ns(p.when)))),
                p.rtt_ns
            });
            rtt_min = std::min(rtt_min, p.rtt_ns);
        }
        // Keep the lowest-RTT quantile (at least 3 once 3+ samples exist) to reject
        // queued Hub replies and Linux RX-coalescing spikes while preserving median
        // robustness against single-min-RTT bias.
        const size_t divisor = std::max<size_t>(1, m_config.four_ts_rtt_divisor);
        size_t n_keep = entries.size();
        if (divisor > 1 && entries.size() > 3) {
            n_keep = std::max<size_t>(3, entries.size() / divisor);
            std::nth_element(entries.begin(),
                             entries.begin() + static_cast<std::ptrdiff_t>(n_keep),
                             entries.end(),
                             [](const FourTsEntry& a, const FourTsEntry& b) {
                                 return a.rtt_ns < b.rtt_ns;
                             });
        }
        std::vector<int64_t> offsets;
        offsets.reserve(n_keep);
        for (size_t i = 0; i < n_keep; ++i)
            offsets.push_back(entries[i].offset_ns);
        const auto mid = offsets.begin() + static_cast<std::ptrdiff_t>(offsets.size() / 2);
        std::nth_element(offsets.begin(), mid, offsets.end());
        InternalEstimate e;
        e.offset_ns = *mid;
        e.uncertainty_ns = std::max<int64_t>(0, rtt_min / 2);
        e.anchor_ns = t_last;
        e.slope = slope;
        return e;
    };

    const auto bestProbe = [this, &medianFourTimestamp]() -> InternalEstimate {
        if (m_probe_samples.back().four_timestamp)
            return medianFourTimestamp();
        // Detrend the newest max_pick_samples probes to the newest probe's
        // time, so a drifting offset doesn't make the oldest probe win.
        const double slope = driftSlope();
        const int64_t t_last = to_ns(m_probe_samples.back().when);
        const size_t n = std::min(m_probe_samples.size(), m_config.max_pick_samples);
        std::vector<ProbeSample> picks(m_probe_samples.end() - static_cast<std::ptrdiff_t>(n),
                                       m_probe_samples.end());
        for (auto& p : picks)
            p.offset_ns += static_cast<int64_t>(std::llround(
                slope * static_cast<double>(t_last - to_ns(p.when))));

        std::vector<size_t> indices(picks.size());
        std::iota(indices.begin(), indices.end(), 0);
        std::sort(indices.begin(), indices.end(),
                  [&picks](size_t a, size_t b) {
                      return picks[a].offset_ns < picks[b].offset_ns;
                  });

        constexpr int64_t GAP_THRESHOLD_NS = 10'000'000;  // 10 ms
        size_t top = indices.size();
        while (top > 1) {
            if (picks[indices[top - 1]].offset_ns -
                picks[indices[top - 2]].offset_ns > GAP_THRESHOLD_NS)
                --top;
            else
                break;
        }

        const auto& best = picks[indices[top - 1]];
        // Average the largest 1/pick_top_divisor (at least one) of the glitch-filtered offsets.
        // Sum differences from the largest: the offsets themselves are ~1.8e18 ns (PTP epoch minus
        // steady_clock), and ten of them overflow int64.
        const size_t n_top = std::max<size_t>(1, top / std::max<size_t>(1, m_config.pick_top_divisor));
        int64_t below_sum = 0;
        for (size_t k = top - n_top; k < top; ++k)
            below_sum += best.offset_ns - picks[indices[k]].offset_ns;
        const int64_t top_mean = best.offset_ns - below_sum / static_cast<int64_t>(n_top);

        // rtt/2 bounds the error only when transit delay is the sole error
        // source. Offsets legitimately spread when round trips differ -- a
        // slower probe yields a lower offset -- and picking the max already
        // compensates for that, so charging the whole spread as uncertainty
        // would double-count an effect that is handled.
        //
        // What rtt/2 cannot bound is spread the round trips do not explain. A
        // device that transmits in blocks latches its reply timestamps to
        // block boundaries, so every offset inherits that quantisation however
        // fast the round trip was: a Gemini NSP produced 187 ms of spread on
        // 20 ms round trips that varied by only ~10 ms. Reporting 10 ms there
        // advertises millisecond confidence for an estimate wrong by a sixth
        // of a second, and a caller checking the uncertainty cannot tell.
        //
        // So charge only the unexplained part. Differing round trips can
        // account for at most (rtt_hi - rtt_lo) / 2 of spread; anything beyond
        // that is a second error source. Halved for the same reason as above:
        // the max-offset pick is the least-delayed sample, so the true offset
        // lies at or above it and the error is one-sided.
        const int64_t spread_ns = best.offset_ns - picks[indices[0]].offset_ns;
        int64_t rtt_lo = INT64_MAX, rtt_hi = 0;
        for (size_t k = 0; k < top; ++k) {
            rtt_lo = std::min(rtt_lo, picks[indices[k]].rtt_ns);
            rtt_hi = std::max(rtt_hi, picks[indices[k]].rtt_ns);
        }
        const int64_t explained_ns = (rtt_hi - rtt_lo) / 2;
        const int64_t unexplained_ns = std::max<int64_t>(0, spread_ns - explained_ns);

        InternalEstimate e;
        e.offset_ns = top_mean;
        e.uncertainty_ns = std::max<int64_t>(best.rtt_ns / 2, unexplained_ns / 2);
        e.anchor_ns = t_last;
        e.slope = slope;
        if (m_config.recent_cap_ns > 0 && m_config.recent_cap_probes > 0) {
            const size_t k0 = m_probe_samples.size() -
                              std::min(m_probe_samples.size(), m_config.recent_cap_probes);
            int64_t recent_max = INT64_MIN;
            for (size_t k = k0; k < m_probe_samples.size(); ++k)
                recent_max = std::max(recent_max, m_probe_samples[k].offset_ns);
            e.offset_ns = std::min(*e.offset_ns, recent_max + m_config.recent_cap_ns);
        }
        return e;
    };

    // Strategy:
    //   1. If probes are reliable (enough samples, tight spread), use the
    //      glitch-filtered max-offset probe.  This is the HUB1 path.
    //   2. Otherwise, if data-packet samples are available, use the
    //      glitch-filtered max raw_offset from data packets.  This is
    //      the NSP path for a *device session* — data-packet timestamps
    //      (from the ADC/PTP clock) are more stable than probe
    //      header->time on the NSP, whose replies are latched to its
    //      transmit blocks.  Only DeviceSession feeds addDataPacketSample,
    //      so this branch is unreachable for the CLIENT-mode instance:
    //      a NATIVE CLIENT inherits its owner's committed offset, and a
    //      CENTRAL CLIENT derives one across instruments instead.
    //   3. If neither is available, use probes anyway (unreliable but
    //      better than nothing).
    if (!m_probe_samples.empty() && probeSpreadOk())
        return bestProbe();

    if (m_data_floor_ns.has_value()) {
        InternalEstimate e;
        e.offset_ns = *m_data_floor_ns;
        // The floor takes the least-delayed sample seen, so its error is
        // whatever delay that sample still carried -- unknowable directly, but
        // the disagreement among samples is evidence for it. Reporting the flat
        // ONE_WAY_DELAY_ESTIMATE_NS claimed 0.7 ms no matter how badly they
        // scattered, the same way rtt/2 did on the probe path.
        //
        // Caveat: with only a handful of samples the spread understates the
        // true uncertainty, since a narrow window is not evidence of a tight
        // one. This floors at the old constant rather than pretending
        // otherwise, but a sample-count term would be better still.
        e.uncertainty_ns = std::max<int64_t>(700'000,  // ONE_WAY_DELAY_ESTIMATE_NS
                                             m_data_spread_ns.value_or(0) / 2);
        return e;
    }

    if (!m_probe_samples.empty())
        return bestProbe();

    return InternalEstimate{};  // offset_ns == nullopt
}

bool ClockSync::externalPlausible(int64_t external_ns,
                                  const InternalEstimate& internal) const {
    // With no own evidence to check against, trust the peer (cold start).
    if (!internal.offset_ns)
        return true;
    const int64_t diff = std::llabs(external_ns - *internal.offset_ns);
    const int64_t band = std::max<int64_t>(
        m_config.external_plausibility_band_ns,
        static_cast<int64_t>(m_config.external_unc_k * internal.uncertainty_ns));
    return diff <= band;
}

void ClockSync::recomputeEstimate() {
    const InternalEstimate internal = computeInternalEstimate();

    // Snapshot the committed offset before we touch it, so the discontinuity
    // epoch is bumped only when the committed value actually steps to a new
    // regime — not when a stable external/peer offset is merely re-affirmed on
    // every sample (which would churn the epoch and defeat the monotonic floor).
    const std::optional<int64_t> prev_committed = m_current_offset_ns;
    const auto stepped = [&](std::optional<int64_t> next) {
        // Discontinuous = the value appears, disappears, or jumps beyond the
        // converge deadband.  Sub-deadband moves leave the timeline in place.
        if (prev_committed.has_value() != next.has_value()) return true;
        return prev_committed && next &&
               std::llabs(*next - *prev_committed) > m_config.commit_deadband_ns;
    };

    // An external (peer-borrowed) offset is treated as a candidate, not an
    // unconditional override.  It is adopted only when it is sanity-consistent
    // with our own evidence, and — because this runs on every probe/data
    // sample — it is re-checked against fresh internal evidence each time, so a
    // stale external offset cannot latch.  An implausible external offset
    // (e.g. a wrong-epoch value that would leak the raw device clock) is
    // rejected and the internal estimate is used instead.
    if (m_external_offset_ns && externalPlausible(*m_external_offset_ns, internal)) {
        // A plausible peer offset is authoritative (and already disciplined at
        // its source), so adopt it directly.
        if (stepped(m_external_offset_ns)) ++m_sync_epoch;
        m_current_offset_ns = m_external_offset_ns;
        m_current_uncertainty_ns = m_external_uncertainty_ns
            ? m_external_uncertainty_ns
            : std::optional<int64_t>(internal.uncertainty_ns);
        m_offset_anchor_ns = 0;
        m_current_slope = 0.0;
        resetDiscipline();
        m_committed_from_external = true;
        return;
    }

    if (internal.offset_ns) {
        // A change of source (external->internal, or first acquisition) is a
        // deliberate event, not jitter — re-acquire directly.  Only the same
        // (internal) source's drift is run through the commit discipline.
        if (m_committed_from_external || !m_current_offset_ns.has_value()) {
            if (stepped(internal.offset_ns)) ++m_sync_epoch;
            m_current_offset_ns = *internal.offset_ns;
            m_current_uncertainty_ns = internal.uncertainty_ns;
            m_offset_anchor_ns = internal.anchor_ns;
            m_current_slope = internal.slope;
            resetDiscipline();
        } else {
            // commitDisciplined() bumps the epoch itself on its discontinuous
            // (cold-start / stepout / step-persist) paths, and leaves it
            // untouched on a smooth slew or a sub-deadband converge.
            commitDisciplined(*internal.offset_ns, internal.uncertainty_ns);
            m_offset_anchor_ns = internal.anchor_ns;
            m_current_slope = internal.slope;
        }
        m_committed_from_external = false;
    } else {
        if (stepped(std::nullopt)) ++m_sync_epoch;
        m_current_offset_ns = std::nullopt;
        m_current_uncertainty_ns = std::nullopt;
        m_offset_anchor_ns = 0;
        m_current_slope = 0.0;
        resetDiscipline();
        m_committed_from_external = false;
    }
}

void ClockSync::resetDiscipline() {
    m_pending_step_count = 0;
    m_nonconverged_streak = 0;
}

void ClockSync::commitDisciplined(int64_t target_offset_ns, int64_t uncertainty_ns) {
    // Cold start: nothing committed yet — accept the target as-is.
    if (!m_current_offset_ns) {
        ++m_sync_epoch;                 // first acquisition is a regime boundary
        m_current_offset_ns = target_offset_ns;
        m_current_uncertainty_ns = uncertainty_ns;
        resetDiscipline();
        return;
    }

    const int64_t residual = target_offset_ns - *m_current_offset_ns;
    const int64_t mag = std::llabs(residual);

    if (mag <= m_config.commit_deadband_ns) {
        // Small change: apply exactly (converged).
        m_current_offset_ns = target_offset_ns;
        m_current_uncertainty_ns = uncertainty_ns;
        resetDiscipline();
        return;
    }

    // Not converged this sample.  If the committed offset has stayed off-target
    // for too long, re-acquire regardless — a backstop for a committed value
    // that slew/step never reconciled (e.g. a lone device with no peer to
    // break the tie).
    if (++m_nonconverged_streak >= m_config.stepout_samples) {
        ++m_sync_epoch;                 // abrupt re-acquire after a stuck offset
        m_current_offset_ns = target_offset_ns;
        m_current_uncertainty_ns = uncertainty_ns;
        resetDiscipline();
        return;
    }

    if (mag <= m_config.slew_max_ns) {
        // Medium change: slew a fraction of the residual toward the target.
        // A transient spike is damped; a sustained change is tracked over
        // several samples.
        m_current_offset_ns = *m_current_offset_ns
            + static_cast<int64_t>(m_config.slew_gain * static_cast<double>(residual));
        m_current_uncertainty_ns = uncertainty_ns;
        m_pending_step_count = 0;
    } else {
        // Large jump: only accept once it persists, so a one-off outlier does
        // not move the committed offset.
        if (++m_pending_step_count >= m_config.step_persist) {
            ++m_sync_epoch;             // confirmed step applied abruptly
            m_current_offset_ns = target_offset_ns;
            m_current_uncertainty_ns = uncertainty_ns;
            resetDiscipline();
        }
        // else: hold the current offset, ignore this sample.
    }
}

double ClockSync::driftSlope() const {
    // Theil-Sen d(offset)/dt over drift_fit_window: the median of pairwise
    // slopes.  Robust to outlier probes (the first reply after connecting is
    // typically ~3.5 ms late), which drag a least-squares fit by hundreds of
    // ppm while its history is short.
    if (m_probe_samples.empty())
        return 0.0;
    const auto& last = m_probe_samples.back();
    const auto cutoff = last.when - m_config.drift_fit_window;
    std::vector<const ProbeSample*> pts;
    for (const auto& p : m_probe_samples)
        if (p.when >= cutoff) pts.push_back(&p);

    // Fit from 1 s of history: at cold start a noisy slope beats none, since
    // without it the pick lags by rate x window (measured on HUB2 cold starts).
    constexpr size_t MIN_FIT_SAMPLES = 10;
    constexpr int64_t MIN_FIT_SPAN_NS = 1'000'000'000;
    constexpr int64_t MIN_PAIR_DT_NS = 500'000'000;  // closer pairs are all noise
    constexpr double MAX_ABS_SLOPE = 500e-6;         // beyond any real clock: distrust
    if (pts.size() < MIN_FIT_SAMPLES ||
        to_ns(last.when) - to_ns(pts.front()->when) < MIN_FIT_SPAN_NS)
        return 0.0;

    std::vector<double> slopes;
    for (size_t i = 0; i < pts.size(); ++i) {
        for (size_t j = i + 1; j < pts.size(); ++j) {
            const int64_t dt = to_ns(pts[j]->when) - to_ns(pts[i]->when);
            if (dt >= MIN_PAIR_DT_NS)
                slopes.push_back(static_cast<double>(pts[j]->offset_ns - pts[i]->offset_ns) /
                                 static_cast<double>(dt));
        }
    }
    if (slopes.empty())
        return 0.0;
    const auto mid = slopes.begin() + static_cast<std::ptrdiff_t>(slopes.size() / 2);
    std::nth_element(slopes.begin(), mid, slopes.end());
    return std::abs(*mid) <= MAX_ABS_SLOPE ? *mid : 0.0;
}

bool ClockSync::probeSpreadOk() const {
    // Internal version — called with m_mutex already held.
    // Require a minimum number of probes: one (or a wild pair of) probe is not
    // enough evidence to declare the probe path reliable.
    if (m_probe_samples.size() < m_config.min_reliable_probes)
        return false;
    // Judge only the spread the round trips cannot explain (as bestProbe's uncertainty does):
    // a reply queued behind configuration traffic legitimately reads up to rtt/2 low, and a few
    // such probes right after connect would otherwise disqualify the probe path for a whole
    // max_probe_age window.  A device that latches replies to transmit blocks (Gemini NSP)
    // still spreads far beyond what its round trips explain.
    int64_t lo = m_probe_samples.front().offset_ns;
    int64_t hi = lo;
    int64_t rtt_lo = m_probe_samples.front().rtt_ns;
    int64_t rtt_hi = rtt_lo;
    for (const auto& p : m_probe_samples) {
        lo = std::min(lo, p.offset_ns);
        hi = std::max(hi, p.offset_ns);
        rtt_lo = std::min(rtt_lo, p.rtt_ns);
        rtt_hi = std::max(rtt_hi, p.rtt_ns);
    }
    constexpr int64_t RELIABLE_THRESHOLD_NS = 10'000'000;  // 10 ms
    return (hi - lo) - (rtt_hi - rtt_lo) / 2 < RELIABLE_THRESHOLD_NS;
}

void ClockSync::pruneExpired(time_point now) {
    const auto probe_cutoff = now - m_config.max_probe_age;
    while (!m_probe_samples.empty() && m_probe_samples.front().when < probe_cutoff) {
        m_probe_samples.pop_front();
    }
}

} // namespace cbdev
