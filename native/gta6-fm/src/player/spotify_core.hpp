/* Spotify handoff and playback policy. Kept independent of CSpot for host tests. */
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <random>
#include <vector>

namespace gta6fm::spotify {

struct BoolCommand {
    const char *name;
    bool enabled;
};

inline constexpr std::array<BoolCommand, 2> context_repeat_commands() noexcept {
    /* Soloist represents repeat mode as independent track/context switches. */
    return {{{"set_repeat_track", false}, {"set_repeat_context", true}}};
}

class PcmBlockRing {
public:
    static constexpr std::uint32_t kSlots = 8;
    static constexpr std::uint32_t kFramesPerBlock = 4096;

    bool push(const void *samples, std::size_t frames) noexcept {
        const std::uint64_t gate = gate_state_.load(std::memory_order_acquire);
        if (!samples || !frames || !(gate & 1u))
            return false;
        const std::uint64_t generation = gate >> 1;
        const std::uint32_t head = head_.load(std::memory_order_relaxed);
        const std::uint32_t tail = tail_.load(std::memory_order_acquire);
        const std::size_t needed = 1 + (frames - 1) / kFramesPerBlock;
        const std::uint32_t occupied = static_cast<std::uint32_t>(head - tail);
        if (needed > kSlots || occupied > kSlots || needed > kSlots - occupied)
            return false;

        std::size_t offset = 0;
        const auto *source = static_cast<const unsigned char *>(samples);
        for (std::size_t n = 0; n < needed; ++n) {
            Block &block = blocks_[(head + static_cast<std::uint32_t>(n)) % kSlots];
            const std::size_t count = std::min<std::size_t>(kFramesPerBlock, frames - offset);
            std::memcpy(block.samples.data(), source + offset * 4, count * 4);
            block.frames = static_cast<std::uint32_t>(count);
            block.generation = generation;
            offset += count;
        }
        /* Publish the whole callback at once; retries cannot duplicate a prefix. */
        head_.store(head + static_cast<std::uint32_t>(needed), std::memory_order_release);
        return true;
    }

    std::size_t pop(std::int16_t *samples, std::size_t max_frames) noexcept {
        if (!samples || !max_frames)
            return 0;
        std::size_t copied = 0;
        while (copied < max_frames) {
            const std::uint32_t tail = tail_.load(std::memory_order_relaxed);
            const std::uint32_t head = head_.load(std::memory_order_acquire);
            if (tail == head)
                break;
            Block &block = blocks_[tail % kSlots];
            const std::uint64_t gate = gate_state_.load(std::memory_order_acquire);
            const bool current = (gate & 1u) && block.generation == (gate >> 1);
            if (!current || consumer_offset_ >= block.frames) {
                consumer_offset_ = 0;
                tail_.store(tail + 1u, std::memory_order_release);
                continue;
            }
            const std::size_t count = std::min<std::size_t>(
                max_frames - copied, block.frames - consumer_offset_);
            std::copy_n(block.samples.data() + consumer_offset_ * 2, count * 2,
                        samples + copied * 2);
            copied += count;
            consumer_offset_ += static_cast<std::uint32_t>(count);
            if (gate_state_.load(std::memory_order_acquire) != gate) {
                /* A source/pause transition raced this read. The caller has not
                   submitted this buffer to the sink yet, so suppress the stale
                   portion and let the next read observe the new generation. */
                std::fill_n(samples, copied * 2, 0);
                return 0;
            }
            if (consumer_offset_ == block.frames) {
                consumer_offset_ = 0;
                tail_.store(tail + 1u, std::memory_order_release);
            }
        }
        return copied;
    }

    /* Source control may run outside the audio consumer. Only update atomics
       here; pop() owns tail_ and consumer_offset_ and discards stale blocks. */
    void set_active(bool active) noexcept {
        std::uint64_t current = gate_state_.load(std::memory_order_acquire);
        for (;;) {
            if (static_cast<bool>(current & 1u) == active)
                return;
            const std::uint64_t next = (((current >> 1) + 1u) << 1) |
                (active ? 1u : 0u);
            if (gate_state_.compare_exchange_weak(current, next,
                    std::memory_order_acq_rel, std::memory_order_acquire))
                return;
        }
    }

    /* Apply a computed gate only if no source, pause, or flush transition has
       occurred since the caller took its snapshot. This prevents a delayed
       worker from reopening a gate closed by a newer controller transition. */
    bool set_active_if_unchanged(bool active, std::uint64_t snapshot) noexcept {
        std::uint64_t current = gate_state_.load(std::memory_order_acquire);
        for (;;) {
            if (current != snapshot)
                return false;
            if (static_cast<bool>(current & 1u) == active)
                return true;
            const std::uint64_t next = (((current >> 1) + 1u) << 1) |
                (active ? 1u : 0u);
            if (gate_state_.compare_exchange_weak(current, next,
                    std::memory_order_acq_rel, std::memory_order_acquire))
                return true;
        }
    }

    /* Generation-based flush does not touch consumer-owned indices. */
    void flush() noexcept {
        gate_state_.fetch_add(2u, std::memory_order_acq_rel);
    }

    /* Producer-side invalidation for CSpot seek/track-flush events. It never
       touches consumer-owned state; the consumer drops the tagged old blocks. */
    void invalidate() noexcept {
        gate_state_.fetch_add(2u, std::memory_order_acq_rel);
    }

    std::uint64_t gate_snapshot() const noexcept {
        return gate_state_.load(std::memory_order_acquire);
    }

    bool active() const noexcept {
        return (gate_state_.load(std::memory_order_acquire) & 1u) != 0;
    }

private:
    struct Block {
        std::array<std::int16_t, kFramesPerBlock * 2> samples{};
        std::uint32_t frames = 0;
        std::uint64_t generation = 0;
    };

    std::array<Block, kSlots> blocks_{};
    alignas(64) std::atomic<std::uint32_t> head_{0}; // producer-owned
    alignas(64) std::atomic<std::uint32_t> tail_{0}; // consumer-owned
    /* Bit zero is active; upper bits are the generation, updated atomically. */
    std::atomic<std::uint64_t> gate_state_{0};
    std::uint32_t consumer_offset_ = 0;
};

class PauseTracker {
public:
    bool update(bool source_active, bool user_paused, bool automatic_paused) noexcept {
        const bool next = !source_active || user_paused || automatic_paused;
        if (next == paused_)
            return false;
        paused_ = next;
        return true;
    }
    bool paused() const noexcept { return paused_; }
private:
    bool paused_ = true;
};

enum class PcmReadiness : std::uint8_t {
    Disconnected,
    AwaitingFormat,
    AwaitingSamples,
    GateClosed,
    Ready,
};

constexpr PcmReadiness pcm_readiness(bool connected, bool formatted,
                                    bool samples_seen, bool gate_open) noexcept {
    if (!connected) return PcmReadiness::Disconnected;
    if (!formatted) return PcmReadiness::AwaitingFormat;
    if (!samples_seen) return PcmReadiness::AwaitingSamples;
    return gate_open ? PcmReadiness::Ready : PcmReadiness::GateClosed;
}

inline constexpr bool track_change_request_complete(bool item_changed,
                                                     bool explicit_track_event) noexcept {
    return item_changed || explicit_track_event;
}

inline constexpr bool should_launch_soloist(bool attempt_made,
                                            bool retry_requested,
                                            bool startup_pending) noexcept {
    return !attempt_made || (retry_requested && !startup_pending);
}

/* Tracks phone pause separately from game policy. Soloist reports state, but
   does not correlate an event to the command that caused it. Keep system
   pause/resume requests in flight until a matching playback state arrives so
   a delayed pause acknowledgement cannot be mistaken for a phone pause. */
class SoloistPauseState {
public:
    void reset() noexcept { state_.store(0, std::memory_order_release); }

    void set_policy(bool allowed) noexcept {
        update([=](std::uint32_t s) {
            return allowed ? (s | kPolicyAllowed) : (s & ~kPolicyAllowed);
        });
    }

    bool begin_system_pause(bool remote_playing) noexcept {
        if (!remote_playing) return false;
        std::uint32_t current = state_.load(std::memory_order_acquire);
        for (;;) {
            if ((current & kPolicyAllowed) ||
                (current & (kSystemPausePending | kSystemForced)))
                return false;
            const std::uint32_t next = current | kSystemPausePending | kSystemForced;
            if (state_.compare_exchange_weak(current, next,
                    std::memory_order_acq_rel, std::memory_order_acquire))
                return true;
        }
    }

    bool resume_required() const noexcept {
        const std::uint32_t s = state_.load(std::memory_order_acquire);
        return (s & (kPolicyAllowed | kSystemForced)) ==
                   (kPolicyAllowed | kSystemForced) &&
               !(s & (kPhonePaused | kSystemResumePending));
    }

    void mark_resume_sent() noexcept {
        update([](std::uint32_t s) { return s | kSystemResumePending; });
    }

    void remote_paused() noexcept {
        update([](std::uint32_t s) {
            if (s & (kSystemPausePending | kSystemForced | kSystemResumePending))
                return (s & ~kSystemPausePending) | kSystemForced;
            return s | kPhonePaused;
        });
    }

    void remote_playing() noexcept {
        update([](std::uint32_t s) {
            return s & ~(kPhonePaused | kSystemPausePending | kSystemForced |
                         kSystemResumePending);
        });
    }

    void connection_lost() noexcept {
        /* Keep the known pause origin across reconnect; the next state snapshot
           will either confirm it or clear it. */
        update([](std::uint32_t s) {
            return s & ~(kSystemPausePending | kSystemResumePending);
        });
    }

    bool phone_paused() const noexcept {
        return (state_.load(std::memory_order_acquire) & kPhonePaused) != 0;
    }

    bool audio_allowed() const noexcept {
        const std::uint32_t s = state_.load(std::memory_order_acquire);
        return (s & kPolicyAllowed) && !(s & (kPhonePaused | kSystemForced));
    }

private:
    static constexpr std::uint32_t kPolicyAllowed = 1u << 0;
    static constexpr std::uint32_t kPhonePaused = 1u << 1;
    static constexpr std::uint32_t kSystemPausePending = 1u << 2;
    static constexpr std::uint32_t kSystemForced = 1u << 3;
    static constexpr std::uint32_t kSystemResumePending = 1u << 4;

    template <typename Update>
    void update(Update &&fn) noexcept {
        std::uint32_t current = state_.load(std::memory_order_acquire);
        for (;;) {
            const std::uint32_t next = fn(current);
            if (state_.compare_exchange_weak(current, next,
                    std::memory_order_acq_rel, std::memory_order_acquire))
                return;
        }
    }

    std::atomic<std::uint32_t> state_{0};
};

inline constexpr bool connect_output_allowed(bool source_active,
                                              bool game_paused) noexcept {
    return source_active && !game_paused;
}

inline constexpr bool connect_resume_allowed(bool output_allowed,
                                              bool system_forced_pause,
                                              bool phone_paused) noexcept {
    return output_allowed && system_forced_pause && !phone_paused;
}

inline constexpr bool connect_queue_index_valid(std::size_t track_count,
                                                 std::uint32_t playing_index) noexcept {
    return track_count != 0 && playing_index <= 32767u &&
        static_cast<std::size_t>(playing_index) < track_count;
}

enum class LinkState : std::uint8_t { Pairing, Connecting, Ready, Disconnected, Reauthorize };

inline bool token_expired(std::uint64_t now_ms, std::uint64_t expires_ms) noexcept {
    return expires_ms == 0 || now_ms >= expires_ms;
}

/* Spotify metadata.pb.h defines OGG_VORBIS_320 as value 2. This gate keeps a
   missing 320 file from silently falling back to a free tier's 96 kbps stream. */
inline constexpr bool is_premium_audio_candidate(std::uint32_t file_format,
                                                  std::uint32_t requested_format) noexcept {
    constexpr std::uint32_t kOggVorbis320 = 2;
    return file_format == kOggVorbis320 && requested_format == kOggVorbis320;
}

inline constexpr LinkState connection_failure_state(bool has_saved_credentials,
                                                     bool credentials_rejected) noexcept {
    if (credentials_rejected) return LinkState::Reauthorize;
    return has_saved_credentials ? LinkState::Disconnected : LinkState::Pairing;
}

inline std::vector<std::size_t> make_order(std::size_t count, bool shuffle,
                                           std::uint32_t seed) {
    std::vector<std::size_t> order(count);
    for (std::size_t i = 0; i < count; ++i)
        order[i] = i;
    if (shuffle && count > 1) {
        std::minstd_rand random(seed ? seed : 1u);
        std::shuffle(order.begin(), order.end(), random);
    }
    return order;
}

} // namespace gta6fm::spotify
