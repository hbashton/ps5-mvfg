// SPDX-License-Identifier: GPL-3.0-or-later
#include "../src/player/spotify_core.hpp"

#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <set>

using namespace gta6fm::spotify;

static void source_switch_discards_old_pcm() {
    PcmBlockRing ring;
    std::array<std::int16_t, 16> old_pcm{};
    old_pcm.fill(11);
    ring.set_active(true);
    assert(ring.push(old_pcm.data(), old_pcm.size() / 2));
    ring.set_active(false);
    ring.set_active(true);
    std::array<std::int16_t, 16> new_pcm{};
    new_pcm.fill(22);
    assert(ring.push(new_pcm.data(), new_pcm.size() / 2));
    std::array<std::int16_t, 16> out{};
    assert(ring.pop(out.data(), out.size() / 2) == out.size() / 2);
    for (auto sample : out) assert(sample == 22);
}

static void flush_discards_a_partially_consumed_block() {
    PcmBlockRing ring;
    ring.set_active(true);
    std::array<std::int16_t, 16> old_pcm{};
    old_pcm.fill(7);
    assert(ring.push(old_pcm.data(), old_pcm.size() / 2));

    std::array<std::int16_t, 4> prefix{};
    assert(ring.pop(prefix.data(), prefix.size() / 2) == prefix.size() / 2);
    for (auto sample : prefix) assert(sample == 7);

    ring.set_active(false);
    ring.flush();
    assert(!ring.push(old_pcm.data(), old_pcm.size() / 2));
    ring.set_active(true);

    std::array<std::int16_t, 8> new_pcm{};
    new_pcm.fill(19);
    assert(ring.push(new_pcm.data(), new_pcm.size() / 2));
    std::array<std::int16_t, 8> out{};
    assert(ring.pop(out.data(), out.size() / 2) == out.size() / 2);
    for (auto sample : out) assert(sample == 19);
}

static void ring_wraps_without_losing_order() {
    PcmBlockRing ring;
    ring.set_active(true);
    std::array<std::int16_t, 8> in{};
    std::array<std::int16_t, 8> out{};
    for (int n = 0; n < 100; ++n) {
        in.fill(static_cast<std::int16_t>(n));
        assert(ring.push(in.data(), in.size() / 2));
        assert(ring.pop(out.data(), out.size() / 2) == out.size() / 2);
        assert(in == out);
    }
}

static void ring_accepts_unaligned_decoder_output() {
    PcmBlockRing ring;
    ring.set_active(true);
    std::array<std::int16_t, 8> expected{{1, -1, 2, -2, 3, -3, 4, -4}};
    std::array<unsigned char, sizeof(expected) + 1> unaligned{};
    std::memcpy(unaligned.data() + 1, expected.data(), sizeof(expected));
    assert(ring.push(unaligned.data() + 1, expected.size() / 2));
    std::array<std::int16_t, 8> actual{};
    assert(ring.pop(actual.data(), actual.size() / 2) == actual.size() / 2);
    assert(actual == expected);
}

static void pause_sources_remain_independent() {
    PauseTracker pause;
    assert(pause.update(true, false, false));
    assert(!pause.paused());
    assert(pause.update(true, true, false));
    assert(pause.paused());
    assert(!pause.update(true, true, true));
    assert(!pause.update(true, false, true));
    assert(pause.paused());
    assert(pause.update(true, false, false));
    assert(!pause.paused());
}

static void connect_audio_route_and_pause_state() {
    assert(connect_output_allowed(true, false));
    assert(!connect_output_allowed(false, false));
    assert(!connect_output_allowed(true, true));
    assert(connect_resume_allowed(true, true, false));
    assert(!connect_resume_allowed(true, true, true));
    assert(!connect_resume_allowed(false, true, false));
}

static void connect_queue_rejects_invalid_remote_indexes() {
    assert(connect_queue_index_valid(1, 0));
    assert(connect_queue_index_valid(3, 2));
    assert(!connect_queue_index_valid(0, 0));
    assert(!connect_queue_index_valid(1, 1));
    assert(!connect_queue_index_valid(40000, 40000));
}

static void shuffle_is_a_permutation_and_reshuffles() {
    const auto first = make_order(256, true, 17);
    const auto again = make_order(256, true, 17);
    const auto fresh = make_order(256, true, 19);
    const auto inorder = make_order(256, false, 19);
    assert(first == again);
    assert(first != fresh);
    for (std::size_t i = 0; i < inorder.size(); ++i) assert(inorder[i] == i);
    std::set<std::size_t> values(first.begin(), first.end());
    assert(values.size() == first.size());
}

static void expiry_and_disconnect_states_are_explicit() {
    assert(!token_expired(100, 101));
    assert(token_expired(101, 101));
    assert(token_expired(1, 0));
    assert(connection_failure_state(true, false) == LinkState::Disconnected);
    assert(connection_failure_state(false, false) == LinkState::Pairing);
    assert(connection_failure_state(true, true) == LinkState::Reauthorize);
}

static void premium_policy_never_selects_free_fallbacks() {
    constexpr std::uint32_t kOgg96 = 0;
    constexpr std::uint32_t kOgg320 = 2;
    assert(is_premium_audio_candidate(kOgg320, kOgg320));
    assert(!is_premium_audio_candidate(kOgg96, kOgg320));
    assert(!is_premium_audio_candidate(kOgg320, kOgg96));
}

int main() {
    source_switch_discards_old_pcm();
    flush_discards_a_partially_consumed_block();
    ring_wraps_without_losing_order();
    ring_accepts_unaligned_decoder_output();
    pause_sources_remain_independent();
    connect_audio_route_and_pause_state();
    connect_queue_rejects_invalid_remote_indexes();
    shuffle_is_a_permutation_and_reshuffles();
    expiry_and_disconnect_states_are_explicit();
    premium_policy_never_selects_free_fallbacks();
}
#include "../src/player/spotify_core.hpp"
// SPDX-License-Identifier: GPL-3.0-or-later
