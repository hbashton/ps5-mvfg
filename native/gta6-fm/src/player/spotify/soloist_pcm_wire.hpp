// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace gta6fm::spotify {

/* Local QEMU/Soloist-to-provider stream framing. All integers are little
 * endian. PCM is interleaved S16LE, stereo, 44.1 kHz, matching the provider's
 * existing input to GTA6-FM's single 44.1 -> 48 kHz resampler. */
class SoloistPcmWireParser {
public:
    static constexpr std::size_t kHeaderBytes = 16;
    static constexpr std::size_t kFormatBytes = 8;
    static constexpr std::size_t kMaxPcmFrames = 4096;
    static constexpr std::size_t kMaxPayloadBytes = kMaxPcmFrames * 4;

    enum class Type : std::uint16_t {
        Format = 1,
        Pcm = 2,
        Pause = 3,
        Resume = 4,
        Flush = 5,
    };

    enum class Status : std::uint8_t {
        Ok,
        InvalidHeader,
        InvalidSequence,
        InvalidPayload,
        UnsupportedFormat,
        PayloadTooLarge,
    };

    struct Event {
        Type type;
        std::uint32_t sequence;
        std::uint32_t sample_rate;
        std::uint16_t channels;
        std::uint16_t encoding;
        const std::uint8_t *payload;
        std::uint32_t payload_bytes;
    };

    template <typename Visitor>
    Status feed(const std::uint8_t *input, std::size_t length, Visitor &&visit) noexcept {
        if (failed_ || (!input && length)) return Status::InvalidHeader;
        while (length) {
            if (header_used_ < kHeaderBytes) {
                const std::size_t take = min(kHeaderBytes - header_used_, length);
                std::memcpy(header_.data() + header_used_, input, take);
                header_used_ += take;
                input += take;
                length -= take;
                if (header_used_ != kHeaderBytes) continue;
                const Status header_status = begin_frame();
                if (header_status != Status::Ok) return fail(header_status);
                if (!payload_bytes_) {
                    const Status frame_status = finish_frame(visit);
                    if (frame_status != Status::Ok) return fail(frame_status);
                }
            }

            if (header_used_ == kHeaderBytes && payload_bytes_) {
                const std::size_t take = min<std::size_t>(
                    payload_bytes_ - payload_used_, length);
                std::memcpy(payload_.data() + payload_used_, input, take);
                payload_used_ += static_cast<std::uint32_t>(take);
                input += take;
                length -= take;
                if (payload_used_ == payload_bytes_) {
                    const Status frame_status = finish_frame(visit);
                    if (frame_status != Status::Ok) return fail(frame_status);
                }
            }
        }
        return Status::Ok;
    }

    void reset() noexcept {
        header_used_ = 0;
        payload_bytes_ = 0;
        payload_used_ = 0;
        has_sequence_ = false;
        last_sequence_ = 0;
        has_format_ = false;
        failed_ = false;
    }

private:
    static constexpr std::uint32_t min(std::uint32_t a, std::uint32_t b) noexcept {
        return a < b ? a : b;
    }

    template <typename T>
    static constexpr T min(T a, T b) noexcept {
        return a < b ? a : b;
    }

    static std::uint16_t le16(const std::uint8_t *p) noexcept {
        return static_cast<std::uint16_t>(p[0]) |
            static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8);
    }

    static std::uint32_t le32(const std::uint8_t *p) noexcept {
        return static_cast<std::uint32_t>(p[0]) |
            (static_cast<std::uint32_t>(p[1]) << 8) |
            (static_cast<std::uint32_t>(p[2]) << 16) |
            (static_cast<std::uint32_t>(p[3]) << 24);
    }

    Status begin_frame() noexcept {
        static constexpr std::array<std::uint8_t, 4> kMagic{{'G', '6', 'S', 'P'}};
        if (std::memcmp(header_.data(), kMagic.data(), kMagic.size()) != 0 ||
            le16(header_.data() + 4) != 1)
            return Status::InvalidHeader;

        const std::uint16_t raw_type = le16(header_.data() + 6);
        if (raw_type < static_cast<std::uint16_t>(Type::Format) ||
            raw_type > static_cast<std::uint16_t>(Type::Flush))
            return Status::InvalidHeader;
        type_ = static_cast<Type>(raw_type);
        sequence_ = le32(header_.data() + 12);
        if (has_sequence_) {
            const std::uint32_t delta = sequence_ - last_sequence_;
            if (delta == 0 || delta >= 0x80000000u) return Status::InvalidSequence;
        }

        payload_bytes_ = le32(header_.data() + 8);
        if (payload_bytes_ > kMaxPayloadBytes) return Status::PayloadTooLarge;
        if ((type_ == Type::Format && payload_bytes_ != kFormatBytes) ||
            (type_ != Type::Format && type_ != Type::Pcm && payload_bytes_ != 0) ||
            (type_ == Type::Pcm && (!payload_bytes_ || payload_bytes_ % 4 != 0)))
            return Status::InvalidPayload;
        if (type_ == Type::Pcm && !has_format_) return Status::InvalidPayload;
        payload_used_ = 0;
        return Status::Ok;
    }

    template <typename Visitor>
    Status finish_frame(Visitor &visit) noexcept {
        Event event{type_, sequence_, 0, 0, 0, payload_.data(), payload_bytes_};
        if (type_ == Type::Format) {
            event.sample_rate = le32(payload_.data());
            event.channels = le16(payload_.data() + 4);
            event.encoding = le16(payload_.data() + 6);
            if (event.sample_rate != 44100 || event.channels != 2 || event.encoding != 1)
                return Status::UnsupportedFormat;
            has_format_ = true;
        }
        visit(event);
        has_sequence_ = true;
        last_sequence_ = sequence_;
        header_used_ = 0;
        payload_bytes_ = 0;
        payload_used_ = 0;
        return Status::Ok;
    }

    Status fail(Status status) noexcept {
        failed_ = true;
        return status;
    }

    std::array<std::uint8_t, kHeaderBytes> header_{};
    std::array<std::uint8_t, kMaxPayloadBytes> payload_{};
    std::size_t header_used_ = 0;
    std::uint32_t payload_bytes_ = 0;
    std::uint32_t payload_used_ = 0;
    std::uint32_t sequence_ = 0;
    std::uint32_t last_sequence_ = 0;
    Type type_ = Type::Format;
    bool has_sequence_ = false;
    bool has_format_ = false;
    bool failed_ = false;
};

} // namespace gta6fm::spotify
