// SPDX-License-Identifier: GPL-3.0-or-later
#include "../src/player/spotify_core.hpp"
#include "../src/player/spotify_provider.h"
#include "../src/player/spotify/soloist_pcm_wire.hpp"

#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <set>
#include <vector>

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

static void stale_gate_snapshot_cannot_reopen_after_pause_flush() {
    PcmBlockRing ring;
    ring.set_active(true);
    const std::uint64_t stale_snapshot = ring.gate_snapshot();

    ring.set_active(false);
    ring.flush();

    assert(!ring.set_active_if_unchanged(true, stale_snapshot));
    assert(!ring.active());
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

static void soloist_delayed_system_pause_is_not_a_phone_pause() {
    SoloistPauseState pause;
    pause.set_policy(true);
    assert(pause.audio_allowed());

    pause.set_policy(false);
    assert(pause.begin_system_pause(true));
    assert(!pause.begin_system_pause(true));
    pause.set_policy(true); // game resumes before Soloist acknowledges pause
    assert(pause.resume_required());
    pause.mark_resume_sent();
    pause.remote_paused(); // delayed acknowledgement for our earlier pause
    assert(!pause.phone_paused());
    assert(!pause.audio_allowed());
    assert(!pause.resume_required()); // only one play command is in flight
    pause.remote_playing();
    assert(pause.audio_allowed());
}

static void soloist_phone_pause_survives_game_resume() {
    SoloistPauseState pause;
    pause.set_policy(true);
    pause.remote_paused();
    assert(pause.phone_paused());
    assert(!pause.audio_allowed());
    pause.set_policy(false);
    pause.set_policy(true);
    assert(!pause.resume_required());
    assert(!pause.audio_allowed());
    pause.remote_playing();
    assert(!pause.phone_paused());
    assert(pause.audio_allowed());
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

static void soloist_context_repeat_disables_track_repeat_first() {
    constexpr auto commands = context_repeat_commands();
    assert(std::strcmp(commands[0].name, "set_repeat_track") == 0);
    assert(!commands[0].enabled);
    assert(std::strcmp(commands[1].name, "set_repeat_context") == 0);
    assert(commands[1].enabled);
}

static void queued_spotify_context_is_not_reissued_each_audio_loop() {
    constexpr char selected[] = "spotify:album:0123456789abcdef";
    assert(spotify_context_request_needed(selected, ""));
    assert(!spotify_context_request_needed(selected, selected));
    assert(spotify_context_request_needed("spotify:playlist:fedcba9876543210", selected));
    assert(!spotify_context_request_needed(nullptr, selected));
    assert(!spotify_context_request_needed("", selected));
}

static void expiry_and_disconnect_states_are_explicit() {
    assert(!token_expired(100, 101));
    assert(token_expired(101, 101));
    assert(token_expired(1, 0));
    assert(connection_failure_state(true, false) == LinkState::Disconnected);
    assert(connection_failure_state(false, false) == LinkState::Pairing);
    assert(connection_failure_state(true, true) == LinkState::Reauthorize);
}

static void pcm_readiness_requires_format_samples_and_open_game_gate() {
    assert(pcm_readiness(false, false, false, false) == PcmReadiness::Disconnected);
    assert(pcm_readiness(true, false, false, false) == PcmReadiness::AwaitingFormat);
    assert(pcm_readiness(true, true, false, true) == PcmReadiness::AwaitingSamples);
    assert(pcm_readiness(true, true, true, false) == PcmReadiness::GateClosed);
    assert(pcm_readiness(true, true, true, true) == PcmReadiness::Ready);
}

static void stale_playback_snapshot_does_not_acknowledge_track_request() {
    assert(!track_change_request_complete(false, false));
    assert(track_change_request_complete(true, false));
    assert(track_change_request_complete(false, true));
}

static void retry_does_not_duplicate_a_pending_soloist_launch() {
    assert(should_launch_soloist(false, false, false));
    assert(!should_launch_soloist(true, false, false));
    assert(!should_launch_soloist(true, true, true));
    assert(should_launch_soloist(true, true, false));
}

static void premium_policy_never_selects_free_fallbacks() {
    constexpr std::uint32_t kOgg96 = 0;
    constexpr std::uint32_t kOgg320 = 2;
    assert(is_premium_audio_candidate(kOgg320, kOgg320));
    assert(!is_premium_audio_candidate(kOgg96, kOgg320));
    assert(!is_premium_audio_candidate(kOgg320, kOgg96));
}

static std::vector<std::uint8_t> wire_frame(std::uint16_t type,
                                             std::uint32_t sequence,
                                             const std::uint8_t *payload,
                                             std::uint32_t payload_bytes) {
    std::vector<std::uint8_t> frame(16 + payload_bytes);
    frame[0] = 'G'; frame[1] = '6'; frame[2] = 'S'; frame[3] = 'P';
    frame[4] = 1; frame[5] = 0;
    frame[6] = static_cast<std::uint8_t>(type);
    frame[7] = static_cast<std::uint8_t>(type >> 8);
    for (unsigned i = 0; i < 4; ++i) {
        frame[8 + i] = static_cast<std::uint8_t>(payload_bytes >> (8 * i));
        frame[12 + i] = static_cast<std::uint8_t>(sequence >> (8 * i));
    }
    if (payload_bytes) std::memcpy(frame.data() + 16, payload, payload_bytes);
    return frame;
}

static void soloist_wire_handles_fragmented_format_and_pcm() {
    SoloistPcmWireParser parser;
    const std::uint8_t format[8] = {0x44, 0xac, 0, 0, 2, 0, 1, 0};
    const std::uint8_t pcm[8] = {1, 0, 2, 0, 3, 0, 4, 0};
    const auto f = wire_frame(1, 1, format, sizeof(format));
    const auto a = wire_frame(2, 2, pcm, sizeof(pcm));
    std::array<std::uint8_t, 8> received{};
    std::size_t received_bytes = 0;
    auto visit = [&](const SoloistPcmWireParser::Event &event) {
        if (event.type == SoloistPcmWireParser::Type::Pcm) {
            received_bytes = event.payload_bytes;
            std::memcpy(received.data(), event.payload, event.payload_bytes);
        }
    };
    assert(parser.feed(f.data(), 7, visit) == SoloistPcmWireParser::Status::Ok);
    assert(parser.feed(f.data() + 7, f.size() - 7, visit) == SoloistPcmWireParser::Status::Ok);
    assert(parser.feed(a.data(), 5, visit) == SoloistPcmWireParser::Status::Ok);
    assert(parser.feed(a.data() + 5, a.size() - 5, visit) == SoloistPcmWireParser::Status::Ok);
    assert(received_bytes == sizeof(pcm));
    assert(std::memcmp(received.data(), pcm, sizeof(pcm)) == 0);
}

static void soloist_wire_rejects_oversized_or_unframed_audio() {
    SoloistPcmWireParser parser;
    const std::uint8_t audio[4] = {0, 0, 0, 0};
    const auto audio_first = wire_frame(2, 1, audio, sizeof(audio));
    auto ignored = [](const SoloistPcmWireParser::Event &) {};
    assert(parser.feed(audio_first.data(), audio_first.size(), ignored) ==
           SoloistPcmWireParser::Status::InvalidPayload);

    parser.reset();
    const auto format = wire_frame(1, 1, nullptr, 0);
    assert(parser.feed(format.data(), format.size(), ignored) ==
           SoloistPcmWireParser::Status::InvalidPayload);

    parser.reset();
    std::array<std::uint8_t, SoloistPcmWireParser::kHeaderBytes> header{};
    header[0] = 'G'; header[1] = '6'; header[2] = 'S'; header[3] = 'P';
    header[4] = 1; header[6] = 2;
    const std::uint32_t oversized = static_cast<std::uint32_t>(
        SoloistPcmWireParser::kMaxPayloadBytes + 4);
    for (unsigned i = 0; i < 4; ++i) header[8 + i] = static_cast<std::uint8_t>(oversized >> (8 * i));
    assert(parser.feed(header.data(), header.size(), ignored) ==
           SoloistPcmWireParser::Status::PayloadTooLarge);
}

static void soloist_wire_rejects_duplicate_sequences_and_bad_audio_sizes() {
    SoloistPcmWireParser parser;
    const std::uint8_t format[8] = {0x44, 0xac, 0, 0, 2, 0, 1, 0};
    const std::uint8_t odd_pcm[3] = {1, 0, 2};
    const auto f = wire_frame(1, 10, format, sizeof(format));
    const auto duplicate = wire_frame(5, 10, nullptr, 0);
    const auto odd = wire_frame(2, 11, odd_pcm, sizeof(odd_pcm));
    auto ignored = [](const SoloistPcmWireParser::Event &) {};
    assert(parser.feed(f.data(), f.size(), ignored) == SoloistPcmWireParser::Status::Ok);
    assert(parser.feed(duplicate.data(), duplicate.size(), ignored) ==
           SoloistPcmWireParser::Status::InvalidSequence);

    parser.reset();
    assert(parser.feed(f.data(), f.size(), ignored) == SoloistPcmWireParser::Status::Ok);
    assert(parser.feed(odd.data(), odd.size(), ignored) ==
           SoloistPcmWireParser::Status::InvalidPayload);
}

int main() {
    source_switch_discards_old_pcm();
    stale_gate_snapshot_cannot_reopen_after_pause_flush();
    flush_discards_a_partially_consumed_block();
    ring_wraps_without_losing_order();
    ring_accepts_unaligned_decoder_output();
    pause_sources_remain_independent();
    soloist_delayed_system_pause_is_not_a_phone_pause();
    soloist_phone_pause_survives_game_resume();
    connect_audio_route_and_pause_state();
    connect_queue_rejects_invalid_remote_indexes();
    shuffle_is_a_permutation_and_reshuffles();
    soloist_context_repeat_disables_track_repeat_first();
    queued_spotify_context_is_not_reissued_each_audio_loop();
    expiry_and_disconnect_states_are_explicit();
    pcm_readiness_requires_format_samples_and_open_game_gate();
    stale_playback_snapshot_does_not_acknowledge_track_request();
    retry_does_not_duplicate_a_pending_soloist_launch();
    premium_policy_never_selects_free_fallbacks();
    soloist_wire_handles_fragmented_format_and_pcm();
    soloist_wire_rejects_oversized_or_unframed_audio();
    soloist_wire_rejects_duplicate_sequences_and_bad_audio_sizes();
}
#include "../src/player/spotify_core.hpp"
// SPDX-License-Identifier: GPL-3.0-or-later
