/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * GTA6-FM bridge to the user-launched Spotify Soloist daemon.
 * Soloist owns Spotify authentication, networking, buffering and decoding.
 * This file owns only local IPC, metadata, and the bounded PCM handoff to
 * GTA6-FM's existing 44.1 kHz -> 48 kHz resampler and single audio sink.
 */
#include "spotify_provider.h"

#include "spotify_core.hpp"
#include "spotify/soloist_pcm_wire.hpp"

#include "civetweb.h"
#include "nlohmann/json.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace gta6fm::spotify {
namespace {

using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;

constexpr std::uint32_t kCommandCap = 32;
constexpr std::size_t kMaxRecent = SPOTIFY_CONTEXT_CAP;
constexpr std::size_t kMaxFavorites = SPOTIFY_CONTEXT_CAP;
constexpr std::size_t kMaxWsMessage = 64 * 1024;
constexpr std::size_t kSocketReadBytes = 4096;
constexpr std::uint16_t kSoloistWsPort = 49327;
constexpr std::uint16_t kSoloistPcmPort = 49328;
constexpr char kQemuElfPath[] = "/data/gta6-fm/spotify/qemu-x86_64-ps5.elf";
constexpr char kRuntimeModePath[] = "/data/gta6-fm/spotify/auth/runtime-mode";
constexpr char kSoloistApiKeyPath[] = "/data/gta6-fm/spotify/auth/soloist-api-key";
constexpr char kPipewireSocketPath[] = "/data/gta6-fm/spotify/auth/run/pipewire-0";
constexpr char kSoloistDataPath[] = "/data/gta6-fm/spotify/auth/session";
constexpr std::uint64_t kQemuElfMaxBytes = 96u * 1024u * 1024u;
constexpr auto kSocketPollMs = 100;
constexpr auto kLoaderTransferTimeout = std::chrono::seconds(30);

enum class CommandType : std::uint32_t {
    menu_open,
    refresh,
    retry_pairing,
    load_context,
    favorite,
    active,
    pause,
    next,
    previous,
    shuffle
};

struct Command {
    CommandType type{};
    std::int32_t arg = 0;
    std::uint32_t generation = 0;
    char uri[SPOTIFY_URI_BYTES]{};
};

/* Bounded lock-free MPSC queue: hooks enqueue fixed-size commands only. */
class CommandRing {
public:
    CommandRing() noexcept {
        for (std::uint32_t i = 0; i < kCommandCap; ++i)
            cells_[i].sequence.store(i, std::memory_order_relaxed);
    }

    bool push(const Command &command) noexcept {
        std::uint32_t pos = write_.load(std::memory_order_relaxed);
        Cell *cell;
        for (;;) {
            cell = &cells_[pos % kCommandCap];
            const std::uint32_t sequence = cell->sequence.load(std::memory_order_acquire);
            const std::int32_t difference = static_cast<std::int32_t>(sequence - pos);
            if (difference == 0) {
                if (write_.compare_exchange_weak(pos, pos + 1u,
                        std::memory_order_relaxed, std::memory_order_relaxed))
                    break;
            } else if (difference < 0) {
                return false;
            } else {
                pos = write_.load(std::memory_order_relaxed);
            }
        }
        cell->command = command;
        cell->sequence.store(pos + 1u, std::memory_order_release);
        return true;
    }

    bool pop(Command &command) noexcept {
        const std::uint32_t pos = read_;
        Cell &cell = cells_[pos % kCommandCap];
        const std::uint32_t sequence = cell.sequence.load(std::memory_order_acquire);
        if (static_cast<std::int32_t>(sequence - (pos + 1u)) != 0)
            return false;
        command = cell.command;
        cell.sequence.store(pos + kCommandCap, std::memory_order_release);
        read_ = pos + 1u;
        return true;
    }

private:
    struct Cell {
        std::atomic<std::uint32_t> sequence{0};
        Command command{};
    };
    std::array<Cell, kCommandCap> cells_{};
    alignas(64) std::atomic<std::uint32_t> write_{0};
    std::uint32_t read_ = 0;
};

struct ContextRecord {
    std::string uri;
    std::string name;
    std::uint32_t kind = 0;
};

bool valid_context_uri(const char *uri) noexcept {
    if (!uri) return false;
    const std::size_t n = strnlen(uri, SPOTIFY_URI_BYTES);
    if (n >= SPOTIFY_URI_BYTES) return false;
    const bool album = n > 14 && std::strncmp(uri, "spotify:album:", 14) == 0;
    const bool playlist = n > 17 && std::strncmp(uri, "spotify:playlist:", 17) == 0;
    if (!album && !playlist) return false;
    for (std::size_t i = album ? 14u : 17u; i < n; ++i) {
        const unsigned char c = static_cast<unsigned char>(uri[i]);
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return true;
}

std::uint32_t context_kind(const std::string &uri) noexcept {
    if (uri.compare(0, 14, "spotify:album:") == 0) return SPOTIFY_CONTEXT_ALBUM;
    if (uri.compare(0, 17, "spotify:playlist:") == 0) return SPOTIFY_CONTEXT_PLAYLIST;
    return 0;
}

std::string clean_label(std::string value) {
    const std::size_t limit = SPOTIFY_NAME_BYTES - 1;
    if (value.size() > limit) {
        std::size_t n = limit;
        while (n && n < value.size() &&
               (static_cast<unsigned char>(value[n]) & 0xc0u) == 0x80u)
            --n;
        value.resize(n);
    }
    for (char &c : value) {
        if (c == '\n' || c == '\r' || c == '\t' || c == '|') c = ' ';
    }
    return value;
}

std::string entity_name(const Json &entity) {
    try {
        const auto &name = entity.at("decorations").at("identity").at("name");
        if (name.is_string()) return clean_label(name.get<std::string>());
    } catch (...) {}
    return {};
}

std::string get_text(const Json &object, const char *key) {
    if (!object.is_object()) return {};
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) return {};
    try { return it->get<std::string>(); } catch (...) { return {}; }
}

void copy_text(char *out, std::size_t capacity, const std::string &value) noexcept {
    if (!out || !capacity) return;
    std::size_t n = std::min(capacity - 1, value.size());
    while (n && n < value.size() &&
           (static_cast<unsigned char>(value[n]) & 0xc0u) == 0x80u)
        --n;
    if (n) std::memcpy(out, value.data(), n);
    out[n] = '\0';
}

void sleep_briefly(const std::atomic<bool> &running, unsigned milliseconds) {
    for (unsigned elapsed = 0; elapsed < milliseconds &&
         running.load(std::memory_order_acquire); elapsed += 10)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

bool ensure_private_directory(const std::string &path) noexcept {
    if (::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) return false;
    struct stat info{};
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    const bool ok = ::fstat(fd, &info) == 0 && S_ISDIR(info.st_mode) &&
                    ::fchmod(fd, 0700) == 0;
    ::close(fd);
    return ok;
}

enum class PipewireSocketState { ready, absent, stale, error };

PipewireSocketState pipewire_socket_state() noexcept {
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return PipewireSocketState::error;
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const std::size_t path_length = std::strlen(kPipewireSocketPath);
    if (path_length >= sizeof(address.sun_path)) {
        ::close(fd);
        return PipewireSocketState::error;
    }
    std::memcpy(address.sun_path, kPipewireSocketPath, path_length + 1);
    const bool connected = ::connect(fd, reinterpret_cast<sockaddr *>(&address),
                                     sizeof(address)) == 0;
    const int connect_error = errno;
    ::close(fd);
    if (connected) return PipewireSocketState::ready;
    if (connect_error == ENOENT) return PipewireSocketState::absent;
    if (connect_error == ECONNREFUSED) return PipewireSocketState::stale;
    return PipewireSocketState::error;
}

bool write_runtime_mode(const char *mode) noexcept {
    if (!mode || (std::strcmp(mode, "pipewire") != 0 &&
                  std::strcmp(mode, "soloist") != 0)) return false;
    int fd = ::open(kRuntimeModePath,
        O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    struct stat info{};
    bool ok = ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) &&
              ::fchmod(fd, 0600) == 0;
    const std::size_t length = std::strlen(mode);
    std::size_t offset = 0;
    while (ok && offset < length) {
        const ssize_t written = ::write(fd, mode + offset, length - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            ok = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (ok && ::fsync(fd) != 0) ok = false;
    if (::close(fd) != 0) ok = false;
    return ok;
}

bool wait_for_pipewire(const std::atomic<bool> &running,
                       std::chrono::milliseconds timeout) {
    const Clock::time_point deadline = Clock::now() + timeout;
    while (running.load(std::memory_order_acquire) && Clock::now() < deadline) {
        if (pipewire_socket_state() == PipewireSocketState::ready) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

bool set_normalization_preference(const std::string &path) {
    std::string content;
    struct stat info{};
    if (::lstat(path.c_str(), &info) == 0) {
        if (!S_ISREG(info.st_mode) || info.st_size < 0 || info.st_size > 256 * 1024)
            return false;
        FILE *file = std::fopen(path.c_str(), "rb");
        if (!file) return false;
        content.resize(static_cast<std::size_t>(info.st_size));
        std::size_t offset = 0;
        while (offset < content.size()) {
            const std::size_t count = std::fread(&content[offset], 1,
                                                  content.size() - offset, file);
            if (!count) {
                const bool ok = std::feof(file) != 0;
                std::fclose(file);
                if (!ok) return false;
                content.resize(offset);
                break;
            }
            offset += count;
        }
        std::fclose(file);
    } else if (errno != ENOENT) {
        return false;
    }

    std::string updated;
    updated.reserve(content.size() + 32);
    std::size_t begin = 0;
    while (begin < content.size()) {
        std::size_t end = content.find('\n', begin);
        const bool has_newline = end != std::string::npos;
        if (!has_newline) end = content.size();
        std::size_t line_end = end;
        if (line_end > begin && content[line_end - 1] == '\r') --line_end;
        const std::string line = content.substr(begin, line_end - begin);
        if (line.rfind("audio.normalize_v2=", 0) != 0) {
            updated.append(content, begin, end - begin);
            if (has_newline) updated.push_back('\n');
            else if (!updated.empty() && updated.back() != '\n') updated.push_back('\n');
        }
        begin = has_newline ? end + 1 : content.size();
    }
    updated += "audio.normalize_v2=false\n";

    const std::string temporary = path + ".gta6fm-tmp";
    int fd = ::open(temporary.c_str(),
        O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    struct stat temporary_info{};
    bool ok = ::fstat(fd, &temporary_info) == 0 && S_ISREG(temporary_info.st_mode) &&
              ::fchmod(fd, 0600) == 0;
    std::size_t offset = 0;
    while (ok && offset < updated.size()) {
        const ssize_t written = ::write(fd, updated.data() + offset, updated.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            ok = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (ok && ::fsync(fd) != 0) ok = false;
    if (::close(fd) != 0) ok = false;
    if (ok && ::rename(temporary.c_str(), path.c_str()) != 0) ok = false;
    if (ok && ::chmod(path.c_str(), 0600) != 0) ok = false;
    if (!ok) (void)::unlink(temporary.c_str());
    return ok;
}

bool ensure_soloist_preferences() {
    const std::string settings = std::string(kSoloistDataPath) + "/settings";
    if (!ensure_private_directory(settings) ||
        !set_normalization_preference(settings + "/prefs"))
        return false;

    const std::string users_path = settings + "/Users";
    DIR *users = ::opendir(users_path.c_str());
    if (!users) return errno == ENOENT;
    bool ok = true;
    for (dirent *entry = ::readdir(users); entry && ok; entry = ::readdir(users)) {
        if (entry->d_name[0] == '.' &&
            (entry->d_name[1] == '\0' ||
             (entry->d_name[1] == '.' && entry->d_name[2] == '\0')))
            continue;
        const std::string user_path = users_path + "/" + entry->d_name;
        struct stat user_info{};
        if (::lstat(user_path.c_str(), &user_info) != 0 || !S_ISDIR(user_info.st_mode)) {
            ok = false;
            break;
        }
        ok = set_normalization_preference(user_path + "/prefs");
    }
    ::closedir(users);
    return ok;
}

bool soloist_control_port_open() noexcept {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(kSoloistWsPort);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const bool open = ::connect(fd, reinterpret_cast<sockaddr *>(&address),
                                sizeof(address)) == 0;
    ::close(fd);
    return open;
}

enum class DaemonLaunchResult {
    started,
    configuration_failed,
    missing_runtime,
    invalid_runtime,
    loader_unavailable,
    transfer_failed,
    pipewire_start_failed,
};

bool wait_for_loader_writable(int fd, const std::atomic<bool> &running,
                              Clock::time_point deadline) noexcept {
    while (running.load(std::memory_order_acquire)) {
        const auto now = Clock::now();
        if (now >= deadline) return false;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - now).count();
        const int timeout = static_cast<int>(std::min<std::int64_t>(
            kSocketPollMs, std::max<std::int64_t>(1, remaining)));
        pollfd writable{};
        writable.fd = fd;
        writable.events = POLLOUT;
        const int ready = ::poll(&writable, 1, timeout);
        if (ready > 0)
            return (writable.revents & POLLOUT) != 0 &&
                   (writable.revents & (POLLERR | POLLHUP | POLLNVAL)) == 0;
        if (ready < 0 && errno != EINTR) return false;
    }
    return false;
}

DaemonLaunchResult send_qemu_elf_to_loader(
    const std::atomic<bool> &running) noexcept {
    int input = ::open(kQemuElfPath, O_RDONLY | O_CLOEXEC);
    if (input < 0) return DaemonLaunchResult::missing_runtime;

    struct stat info{};
    if (::fstat(input, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_size < 64 || static_cast<std::uint64_t>(info.st_size) > kQemuElfMaxBytes) {
        ::close(input);
        return DaemonLaunchResult::invalid_runtime;
    }

    std::array<std::uint8_t, 20> elf_header{};
    const ssize_t header_size = ::read(input, elf_header.data(), elf_header.size());
    const bool valid_elf = header_size == static_cast<ssize_t>(elf_header.size()) &&
        elf_header[0] == 0x7f && elf_header[1] == 'E' &&
        elf_header[2] == 'L' && elf_header[3] == 'F' &&
        elf_header[4] == 2 && elf_header[5] == 1 &&
        elf_header[18] == 62 && elf_header[19] == 0;
    if (!valid_elf || ::lseek(input, 0, SEEK_SET) != 0) {
        ::close(input);
        return DaemonLaunchResult::invalid_runtime;
    }

    int output = ::socket(AF_INET, SOCK_STREAM, 0);
    if (output < 0) {
        ::close(input);
        return DaemonLaunchResult::loader_unavailable;
    }
    const int old_flags = ::fcntl(output, F_GETFL, 0);
    if (old_flags < 0 || ::fcntl(output, F_SETFL, old_flags | O_NONBLOCK) != 0) {
        ::close(output);
        ::close(input);
        return DaemonLaunchResult::loader_unavailable;
    }

    sockaddr_in loader{};
    loader.sin_family = AF_INET;
    loader.sin_port = htons(9021);
    loader.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const Clock::time_point deadline = Clock::now() + kLoaderTransferTimeout;
    int connected = ::connect(output, reinterpret_cast<sockaddr *>(&loader), sizeof(loader));
    if (connected != 0 && errno == EINPROGRESS &&
        wait_for_loader_writable(output, running, deadline)) {
        int socket_error = 0;
        socklen_t error_size = sizeof(socket_error);
        connected = (::getsockopt(output, SOL_SOCKET, SO_ERROR,
                                  &socket_error, &error_size) == 0 && socket_error == 0)
            ? 0 : -1;
    }
    if (connected != 0) {
        ::close(output);
        ::close(input);
        return DaemonLaunchResult::loader_unavailable;
    }

    std::array<std::uint8_t, 64 * 1024> buffer{};
    std::uint64_t sent = 0;
    const std::uint64_t expected = static_cast<std::uint64_t>(info.st_size);
    bool complete = true;
    while (sent < expected && running.load(std::memory_order_acquire) &&
           Clock::now() < deadline) {
        const std::size_t wanted = static_cast<std::size_t>(
            std::min<std::uint64_t>(buffer.size(), expected - sent));
        const ssize_t count = ::read(input, buffer.data(), wanted);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            complete = false;
            break;
        }

        std::size_t offset = 0;
        const std::size_t chunk_size = static_cast<std::size_t>(count);
        while (offset < chunk_size) {
            const ssize_t written = ::send(output, buffer.data() + offset,
                chunk_size - offset, MSG_NOSIGNAL);
            if (written < 0 && errno == EINTR) continue;
            if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
                wait_for_loader_writable(output, running, deadline))
                continue;
            if (written <= 0) {
                complete = false;
                break;
            }
            offset += static_cast<std::size_t>(written);
            sent += static_cast<std::size_t>(written);
        }
        if (!complete) break;
    }

    (void)::shutdown(output, SHUT_WR);
    ::close(output);
    ::close(input);
    return complete && sent == expected
        ? DaemonLaunchResult::started : DaemonLaunchResult::transfer_failed;
}

DaemonLaunchResult launch_soloist_daemon(const std::atomic<bool> &running) {
    if (!ensure_soloist_preferences()) return DaemonLaunchResult::configuration_failed;

    PipewireSocketState pipewire = pipewire_socket_state();
    if (pipewire == PipewireSocketState::error)
        return DaemonLaunchResult::pipewire_start_failed;
    if (pipewire == PipewireSocketState::stale) {
        if (::unlink(kPipewireSocketPath) != 0 && errno != ENOENT)
            return DaemonLaunchResult::pipewire_start_failed;
        pipewire = PipewireSocketState::absent;
    }
    if (pipewire == PipewireSocketState::absent) {
        if (!write_runtime_mode("pipewire"))
            return DaemonLaunchResult::configuration_failed;
        const DaemonLaunchResult start_pipewire = send_qemu_elf_to_loader(running);
        if (start_pipewire != DaemonLaunchResult::started) return start_pipewire;
        if (!wait_for_pipewire(running, std::chrono::seconds(15)))
            return DaemonLaunchResult::pipewire_start_failed;
    }

    if (!write_runtime_mode("soloist"))
        return DaemonLaunchResult::configuration_failed;
    return send_qemu_elf_to_loader(running);
}

class Provider {
public:
    Provider() { state_.remote_context = 1; }
    ~Provider() { shutdown(); }

    int start(const char *dir, spotify_provider_log_fn logger) {
        std::lock_guard<std::mutex> lifecycle(lifecycle_lock_);
        try {
            if (running_.load(std::memory_order_acquire)) return 0;
            if (worker_.joinable()) worker_.join();
            if (pcm_worker_.joinable()) pcm_worker_.join();
            data_dir_ = dir && dir[0] ? dir : "/data/gta6-fm";
            logger_.store(logger, std::memory_order_release);
            desired_active_.store(false, std::memory_order_release);
            desired_paused_.store(true, std::memory_order_release);
            daemon_launch_requested_.store(false, std::memory_order_release);
            pause_state_.reset();
            awaiting_track_change_.store(false, std::memory_order_release);
            generation_.fetch_add(1u, std::memory_order_acq_rel);
            running_.store(true, std::memory_order_release);
            worker_ = std::thread(&Provider::run, this);
        } catch (...) {
            running_.store(false, std::memory_order_release);
            return -1;
        }
        return 0;
    }

    void shutdown() {
        std::lock_guard<std::mutex> lifecycle(lifecycle_lock_);
        running_.store(false, std::memory_order_release);
        ring_.set_active(false);
        ring_.flush();
        if (worker_.joinable()) worker_.join();
        if (pcm_worker_.joinable()) pcm_worker_.join();
    }

    bool enqueue(CommandType type, int arg = 0, const char *uri = nullptr) noexcept {
        if (!running_.load(std::memory_order_acquire)) return false;
        Command command{};
        command.type = type;
        command.arg = arg;
        command.generation = generation_.load(std::memory_order_acquire);
        if (uri) {
            const std::size_t n = std::strlen(uri);
            if (!n || n >= sizeof(command.uri)) return false;
            std::memcpy(command.uri, uri, n);
        }
        return commands_.push(command);
    }

    void retry_pairing() noexcept {
        if (!running_.load(std::memory_order_acquire)) return;
        daemon_launch_requested_.store(true, std::memory_order_release);
        (void)enqueue(CommandType::retry_pairing);
    }

    void set_active(bool active) noexcept {
        const bool old = desired_active_.exchange(active, std::memory_order_acq_rel);
        if (old == active) return;
        if (!active) gate_and_flush();
        (void)enqueue(CommandType::active, active ? 1 : 0);
    }

    void set_paused(bool paused) noexcept {
        const bool old = desired_paused_.exchange(paused, std::memory_order_acq_rel);
        if (old == paused) return;
        if (paused) gate_and_flush();
        (void)enqueue(CommandType::pause, paused ? 1 : 0);
    }

    bool select_context(const char *uri, bool shuffle) noexcept {
        if (!valid_context_uri(uri)) return false;
        desired_active_.store(true, std::memory_order_release);
        desired_shuffle_.store(shuffle, std::memory_order_release);
        const bool was_waiting = awaiting_track_change_.exchange(true,
            std::memory_order_acq_rel);
        gate_and_flush();
        if (!enqueue(CommandType::load_context, shuffle ? 1 : 0, uri)) {
            if (!was_waiting) awaiting_track_change_.store(false, std::memory_order_release);
            apply_ring_gate();
            return false;
        }
        return true;
    }

    void next() noexcept {
        const bool was_waiting = awaiting_track_change_.exchange(true,
            std::memory_order_acq_rel);
        gate_and_flush();
        if (!enqueue(CommandType::next) && !was_waiting) {
            awaiting_track_change_.store(false, std::memory_order_release);
            apply_ring_gate();
        }
    }

    void previous() noexcept {
        const bool was_waiting = awaiting_track_change_.exchange(true,
            std::memory_order_acq_rel);
        gate_and_flush();
        if (!enqueue(CommandType::previous) && !was_waiting) {
            awaiting_track_change_.store(false, std::memory_order_release);
            apply_ring_gate();
        }
    }

    void set_shuffle(bool shuffle) noexcept {
        desired_shuffle_.store(shuffle, std::memory_order_release);
        (void)enqueue(CommandType::shuffle, shuffle ? 1 : 0);
    }

    bool favorite(const char *uri, bool save) noexcept {
        return valid_context_uri(uri) &&
            enqueue(CommandType::favorite, save ? 1 : 0, uri);
    }

    std::size_t read_pcm(std::int16_t *out, std::size_t frames) noexcept {
        return ring_.pop(out, frames);
    }

    void snapshot(spotify_provider_snapshot *out) noexcept {
        if (!out) return;
        std::lock_guard<std::mutex> guard(state_lock_);
        *out = state_;
    }

private:
    void log(const char *message) noexcept {
        auto logger = logger_.load(std::memory_order_acquire);
        if (logger) logger(message ? message : "");
    }

    void gate_and_flush() noexcept {
        ring_.set_active(false);
        ring_.flush();
        std::lock_guard<std::mutex> guard(state_lock_);
        ++state_.audio_revision;
    }

    bool ensure_storage() {
        const std::string dir = data_dir_ + "/spotify";
        if (!ensure_private_directory(dir)) return false;
        const std::string auth_dir = dir + "/auth";
        if (!ensure_private_directory(auth_dir) ||
            !ensure_private_directory(auth_dir + "/run") ||
            !ensure_private_directory(auth_dir + "/config") ||
            !ensure_private_directory(auth_dir + "/data") ||
            !ensure_private_directory(auth_dir + "/cache") ||
            !ensure_private_directory(auth_dir + "/session"))
            return false;
        const std::string key_path = auth_dir + "/soloist-api-key";
        const int key_fd = ::open(key_path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (key_fd >= 0) {
            struct stat key_info{};
            const bool key_ok = ::fstat(key_fd, &key_info) == 0 &&
                S_ISREG(key_info.st_mode) && ::fchmod(key_fd, 0600) == 0;
            ::close(key_fd);
            if (!key_ok)
                return false;
        } else if (errno != ENOENT) {
            return false;
        }
        favorites_path_ = dir + "/favorites.txt";
        recent_path_ = dir + "/recent-contexts.txt";
        return true;
    }

    void load_context_file(const std::string &path, std::vector<ContextRecord> &items,
                           std::size_t cap) {
        FILE *file = std::fopen(path.c_str(), "r");
        if (!file) return;
        char line[SPOTIFY_URI_BYTES + SPOTIFY_NAME_BYTES + 4]{};
        while (items.size() < cap && std::fgets(line, sizeof(line), file)) {
            line[strcspn(line, "\r\n")] = '\0';
            char *separator = std::strchr(line, '|');
            if (separator) *separator++ = '\0';
            if (!valid_context_uri(line)) continue;
            ContextRecord item{};
            item.uri = line;
            item.name = separator && separator[0] ? clean_label(separator) : item.uri;
            item.kind = context_kind(item.uri);
            items.push_back(std::move(item));
        }
        std::fclose(file);
    }

    void persist_context_file(const std::string &path,
                              const std::vector<ContextRecord> &items) {
        FILE *file = std::fopen(path.c_str(), "w");
        if (!file) {
            log("Spotify Soloist: could not save local context list");
            return;
        }
        for (const auto &item : items)
            std::fprintf(file, "%s|%s\n", item.uri.c_str(), clean_label(item.name).c_str());
        std::fflush(file);
        std::fclose(file);
        (void)chmod(path.c_str(), 0600);
    }

    void load_lists() {
        std::vector<ContextRecord> favorites;
        std::vector<ContextRecord> recent;
        load_context_file(favorites_path_, favorites, kMaxFavorites);
        load_context_file(recent_path_, recent, kMaxRecent);
        std::lock_guard<std::mutex> guard(state_lock_);
        favorites_ = std::move(favorites);
        recent_ = std::move(recent);
        publish_lists_locked();
    }

    void publish_lists_locked() {
        state_.favorite_count = static_cast<std::uint32_t>(
            std::min(favorites_.size(), kMaxFavorites));
        state_.recent_count = static_cast<std::uint32_t>(
            std::min(recent_.size(), kMaxRecent));
        for (std::uint32_t i = 0; i < state_.favorite_count; ++i)
            copy_context(state_.favorites[i], favorites_[i]);
        for (std::uint32_t i = state_.favorite_count; i < SPOTIFY_CONTEXT_CAP; ++i)
            state_.favorites[i] = {};
        for (std::uint32_t i = 0; i < state_.recent_count; ++i)
            copy_context(state_.recent[i], recent_[i]);
        for (std::uint32_t i = state_.recent_count; i < SPOTIFY_CONTEXT_CAP; ++i)
            state_.recent[i] = {};
        ++state_.lists_revision;
    }

    static void copy_context(spotify_context_item &out, const ContextRecord &item) noexcept {
        std::memset(&out, 0, sizeof(out));
        copy_text(out.uri, sizeof(out.uri), item.uri);
        copy_text(out.name, sizeof(out.name), item.name);
        out.kind = item.kind;
    }

    void set_status(std::uint32_t status, const char *detail) noexcept {
        std::lock_guard<std::mutex> guard(state_lock_);
        state_.status = status;
        copy_text(state_.detail, sizeof(state_.detail), detail ? detail : "");
    }

    void refresh_pcm_status() noexcept {
        if (!logged_in_.load(std::memory_order_acquire)) return;
        switch (pcm_readiness(
            pcm_connected_.load(std::memory_order_acquire),
            pcm_format_seen_.load(std::memory_order_acquire),
            pcm_sample_seen_.load(std::memory_order_acquire),
            audio_allowed())) {
        case PcmReadiness::Disconnected:
            set_status(SPOTIFY_STATUS_CONNECTING,
                       "Spotify paired · waiting for the Soloist PCM bridge");
            break;
        case PcmReadiness::AwaitingFormat:
            set_status(SPOTIFY_STATUS_CONNECTING,
                       "Spotify PCM link connected · waiting for its audio format");
            break;
        case PcmReadiness::AwaitingSamples:
            set_status(SPOTIFY_STATUS_CONNECTING,
                       "Spotify PCM format accepted · waiting for audio samples");
            break;
        case PcmReadiness::GateClosed:
            set_status(SPOTIFY_STATUS_CONNECTING,
                       "Spotify PCM received · playback is paused by its active gate");
            break;
        case PcmReadiness::Ready:
            set_status(SPOTIFY_STATUS_READY,
                       "Spotify PCM received · playback gate is open");
            break;
        }
    }

    void set_track(const std::string &track, const std::string &artist,
                   const std::string &uri, bool explicit_track_event = false) {
        bool changed = false;
        {
            std::lock_guard<std::mutex> guard(state_lock_);
            changed = track != state_.track || artist != state_.artist ||
                (!uri.empty() && uri != current_track_uri_);
            copy_text(state_.track, sizeof(state_.track), track);
            copy_text(state_.artist, sizeof(state_.artist), artist);
            if (!uri.empty()) current_track_uri_ = uri;
            if (changed) ++state_.audio_revision;
        }
        if (changed) ring_.flush();
        if (track_change_request_complete(changed, explicit_track_event))
            awaiting_track_change_.store(false, std::memory_order_release);
        apply_ring_gate();
    }

    void set_playback(bool playing, bool paused) noexcept {
        state_playing_.store(playing, std::memory_order_release);
        std::lock_guard<std::mutex> guard(state_lock_);
        state_.playing = playing ? 1u : 0u;
        state_.paused = paused ? 1u : 0u;
    }

    bool audio_allowed() const noexcept {
        return desired_active_.load(std::memory_order_acquire) &&
            !desired_paused_.load(std::memory_order_acquire) &&
            ws_alive_.load(std::memory_order_acquire) &&
            logged_in_.load(std::memory_order_acquire) &&
            pcm_connected_.load(std::memory_order_acquire) &&
            pause_state_.audio_allowed() &&
            !awaiting_track_change_.load(std::memory_order_acquire) &&
            !pcm_paused_.load(std::memory_order_acquire);
    }

    void apply_ring_gate() noexcept {
        bool stable = false;
        for (unsigned attempt = 0; attempt < 8; ++attempt) {
            const std::uint64_t snapshot = ring_.gate_snapshot();
            const bool allowed = audio_allowed();
            if (!ring_.set_active_if_unchanged(allowed, snapshot))
                continue;
            if (allowed != audio_allowed())
                continue;
            stable = true;
            break;
        }
        if (!stable)
            ring_.set_active(false);
        const bool allowed = stable && ring_.active();
        const bool previous = last_audio_gate_open_.exchange(
            allowed, std::memory_order_acq_rel);
        if (previous != allowed && pcm_sample_seen_.load(std::memory_order_acquire)) {
            log(allowed ? "Spotify PCM feed gate opened after samples arrived"
                        : "Spotify PCM feed gate closed after samples arrived");
            refresh_pcm_status();
        }
    }

    void add_recent(const std::string &uri, const std::string &name) {
        if (!valid_context_uri(uri.c_str())) return;
        const std::uint32_t kind = context_kind(uri);
        std::vector<ContextRecord> copy;
        {
            std::lock_guard<std::mutex> guard(state_lock_);
            recent_.erase(std::remove_if(recent_.begin(), recent_.end(),
                [&](const ContextRecord &entry) { return entry.uri == uri; }), recent_.end());
            recent_.insert(recent_.begin(), ContextRecord{uri,
                name.empty() ? uri : clean_label(name), kind});
            if (recent_.size() > kMaxRecent) recent_.resize(kMaxRecent);
            publish_lists_locked();
            copy = recent_;
            if (uri == local_request_uri_)
                state_.remote_context = 0;
            else
                state_.remote_context = 1;
        }
        persist_context_file(recent_path_, copy);
    }

    void add_favorite(const std::string &uri, bool save) {
        std::vector<ContextRecord> copy;
        {
            std::lock_guard<std::mutex> guard(state_lock_);
            auto it = std::find_if(favorites_.begin(), favorites_.end(),
                [&](const ContextRecord &entry) { return entry.uri == uri; });
            if (save) {
                if (it == favorites_.end() && favorites_.size() < kMaxFavorites) {
                    auto recent = std::find_if(recent_.begin(), recent_.end(),
                        [&](const ContextRecord &entry) { return entry.uri == uri; });
                    favorites_.insert(favorites_.begin(), recent != recent_.end()
                        ? *recent : ContextRecord{uri, uri, context_kind(uri)});
                }
            } else if (it != favorites_.end()) {
                favorites_.erase(it);
            }
            publish_lists_locked();
            copy = favorites_;
        }
        persist_context_file(favorites_path_, copy);
    }

    static std::string track_artist(const Json &item) {
        std::string result;
        const Json *creators = nullptr;
        if (item.is_object()) {
            const auto decorations = item.find("decorations");
            if (decorations != item.end() && decorations->is_object()) {
                const auto nested = decorations->find("creators");
                if (nested != decorations->end() && nested->is_array())
                    creators = &*nested;
            }
            if (!creators) {
                const auto top_level = item.find("creators");
                if (top_level != item.end() && top_level->is_array())
                    creators = &*top_level;
            }
        }
        if (!creators) return result;
        for (const auto &creator : *creators) {
            if (result.size() >= SPOTIFY_TEXT_BYTES - 1) break;
            const auto entity = creator.find("entity");
            if (entity == creator.end()) continue;
            const std::string name = entity_name(*entity);
            if (name.empty()) continue;
            const std::size_t extra = name.size() + (result.empty() ? 0u : 2u);
            if (extra > SPOTIFY_TEXT_BYTES - 1 - result.size()) break;
            if (!result.empty()) result += ", ";
            result += name;
        }
        return result;
    }

    void update_context(const Json &entity, bool remote) {
        const std::string uri = get_text(entity, "uri");
        if (!valid_context_uri(uri.c_str())) return;
        const std::string name = entity_name(entity);
        add_recent(uri, name);
        bool changed = false;
        {
            std::lock_guard<std::mutex> guard(state_lock_);
            changed = uri != current_context_uri_;
            current_context_uri_ = uri;
            state_.remote_context = remote && uri != local_request_uri_ ? 1u : 0u;
            if (changed) ++state_.audio_revision;
        }
        if (changed) {
            awaiting_track_change_.store(true, std::memory_order_release);
            ring_.set_active(false);
            ring_.flush();
        }
    }

    void update_playback_status(const std::string &status) noexcept {
        const bool playing = status == "playing" || status == "buffering";
        if (playing) pause_state_.remote_playing();
        else if (status == "paused") pause_state_.remote_paused();
        set_playback(playing, !playing);
        apply_ring_gate();
    }

    void on_playback_state(const Json &message) {
        const std::string status = get_text(message, "status");
        update_playback_status(status);

        const auto context = message.find("context");
        if (context != message.end() && context->is_object())
            update_context(*context, true);
        const auto item = message.find("item");
        if (item != message.end() && item->is_object()) {
            const std::string name = entity_name(*item);
            const std::string artist = track_artist(*item);
            /* A state snapshot can still describe the old item while a
               Next/Previous or context request is in flight. Only an item
               change or the dedicated track_changed event may reopen audio. */
            set_track(name, artist, get_text(*item, "uri"));
        }
        try {
            const auto options = message.at("options");
            const auto shuffle = options.find("shuffle");
            if (shuffle != options.end() && shuffle->is_boolean()) {
                const bool value = shuffle->get<bool>();
                desired_shuffle_.store(value, std::memory_order_release);
                std::lock_guard<std::mutex> guard(state_lock_);
                state_.shuffle = value ? 1u : 0u;
            }
        } catch (...) {}
        apply_ring_gate();
    }

    void on_ws_message(const Json &message) {
        const std::string type = get_text(message, "type");
        if (type == "auth_state") {
            bool logged_in = false;
            const auto field = message.find("logged_in");
            if (field != message.end() && field->is_boolean()) logged_in = field->get<bool>();
            const bool previous = logged_in_.exchange(logged_in, std::memory_order_acq_rel);
            if (previous != logged_in)
                log(logged_in ? "Spotify Soloist authorization is active"
                              : "Spotify Soloist authorization is not active");
            if (logged_in) {
                authenticated_once_.store(true, std::memory_order_release);
                refresh_pcm_status();
            } else {
                ring_.set_active(false);
                ring_.flush();
                const bool reauthorize = authenticated_once_.load(std::memory_order_acquire);
                set_status(reauthorize ? SPOTIFY_STATUS_REAUTHORIZE : SPOTIFY_STATUS_PAIRING,
                    reauthorize ? "Spotify authorization expired · reauthorize Soloist"
                                : "Open Spotify on your phone and choose GTA6-FM · Premium required");
            }
            apply_ring_gate();
        } else if (type == "playback_state") {
            on_playback_state(message);
        } else if (type == "track_changed") {
            const auto item = message.find("item");
            if (item != message.end() && item->is_object())
                set_track(entity_name(*item), track_artist(*item),
                          get_text(*item, "uri"), true);
        } else if (type == "context_changed") {
            const auto context = message.find("context");
            if (context != message.end() && context->is_object())
                update_context(*context, true);
        } else if (type == "playback_changed") {
            const std::string status = get_text(message, "status");
            update_playback_status(status);
        } else if (type == "options_changed") {
            try {
                const auto &options = message.at("options");
                const auto it = options.find("shuffle");
                if (it != options.end() && it->is_boolean()) {
                    const bool shuffle = it->get<bool>();
                    desired_shuffle_.store(shuffle, std::memory_order_release);
                    std::lock_guard<std::mutex> guard(state_lock_);
                    state_.shuffle = shuffle ? 1u : 0u;
                }
            } catch (...) {}
        } else if (type == "error") {
            set_status(SPOTIFY_STATUS_ERROR,
                       "Soloist rejected a playback command · check Premium account and pairing");
        }
    }

    void handle_ws_text(const char *data, std::size_t length) noexcept {
        if (!data || !length || length > kMaxWsMessage) return;
        try {
            Json message = Json::parse(data, data + length, nullptr, false);
            if (!message.is_discarded() && message.is_object()) on_ws_message(message);
        } catch (...) {
            /* Ignore malformed local events; never log payloads or credentials. */
        }
    }

    static int ws_data_handler(struct mg_connection *, int bits, char *data,
                               std::size_t length, void *user_data) {
        auto *self = static_cast<Provider *>(user_data);
        if (!self) return 0;
        const int opcode = bits & 0x0f;
        const bool final = (bits & 0x80) != 0;
        if (opcode == MG_WEBSOCKET_OPCODE_TEXT) {
            self->ws_message_used_ = 0;
            self->ws_fragmenting_ = !final;
        } else if (opcode == MG_WEBSOCKET_OPCODE_CONTINUATION) {
            if (!self->ws_fragmenting_) return 1;
        } else if (opcode == MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE) {
            return 0;
        } else {
            return 1;
        }
        if (length > kMaxWsMessage - self->ws_message_used_) {
            self->ws_message_used_ = 0;
            self->ws_fragmenting_ = false;
            return 1;
        }
        if (length) std::memcpy(self->ws_message_.data() + self->ws_message_used_, data, length);
        self->ws_message_used_ += length;
        if (final) {
            self->ws_fragmenting_ = false;
            self->handle_ws_text(self->ws_message_.data(), self->ws_message_used_);
            self->ws_message_used_ = 0;
        }
        return 1;
    }

    static void ws_close_handler(const struct mg_connection *, void *user_data) {
        auto *self = static_cast<Provider *>(user_data);
        if (!self) return;
        self->ws_alive_.store(false, std::memory_order_release);
        self->logged_in_.store(false, std::memory_order_release);
        self->last_audio_gate_open_.store(false, std::memory_order_release);
        self->transport_was_allowed_.store(false, std::memory_order_release);
        self->pause_state_.connection_lost();
        self->ring_.set_active(false);
        self->ring_.flush();
        self->set_playback(false, true);
        self->set_status(SPOTIFY_STATUS_DISCONNECTED,
                         "Spotify Soloist disconnected · reconnecting on PS5");
    }

    bool send_json(struct mg_connection *connection, const std::string &message) {
        if (!connection || !ws_alive_.load(std::memory_order_acquire)) return false;
        const int written = mg_websocket_client_write(connection,
            MG_WEBSOCKET_OPCODE_TEXT, message.data(), message.size());
        if (written <= 0) {
            ws_alive_.store(false, std::memory_order_release);
            return false;
        }
        return true;
    }

    bool send_command(struct mg_connection *connection, const char *command) {
        char json[128];
        const int count = std::snprintf(json, sizeof(json),
            "{\"type\":\"command\",\"command\":\"%s\"}", command);
        return count > 0 && static_cast<std::size_t>(count) < sizeof(json) &&
            send_json(connection, std::string(json, static_cast<std::size_t>(count)));
    }

    bool send_context(struct mg_connection *connection, const char *uri) {
        if (!valid_context_uri(uri)) return false;
        char json[SPOTIFY_URI_BYTES + 128];
        const int count = std::snprintf(json, sizeof(json),
            "{\"type\":\"command\",\"command\":\"play\",\"uri\":\"%s\"}", uri);
        return count > 0 && static_cast<std::size_t>(count) < sizeof(json) &&
            send_json(connection, std::string(json, static_cast<std::size_t>(count)));
    }

    bool send_boolean_command(struct mg_connection *connection, const char *command,
                              const char *field, bool value) {
        char json[160];
        const int count = std::snprintf(json, sizeof(json),
            "{\"type\":\"command\",\"command\":\"%s\",\"%s\":%s}",
            command, field, value ? "true" : "false");
        return count > 0 && static_cast<std::size_t>(count) < sizeof(json) &&
            send_json(connection, std::string(json, static_cast<std::size_t>(count)));
    }

    void set_context_repeat(struct mg_connection *connection) {
        for (const BoolCommand &command : context_repeat_commands())
            (void)send_boolean_command(connection, command.name, "enabled",
                                       command.enabled);
    }

    void apply_transport(struct mg_connection *connection) {
        const bool policy_allows = desired_active_.load(std::memory_order_acquire) &&
            !desired_paused_.load(std::memory_order_acquire);
        pause_state_.set_policy(policy_allows);
        const bool remote_playing = state_playing_.load(std::memory_order_acquire);
        const bool was_allowed = transport_was_allowed_.exchange(policy_allows,
            std::memory_order_acq_rel);

        if (!policy_allows) {
            apply_ring_gate();
            if (pause_state_.begin_system_pause(remote_playing))
                (void)send_command(connection, "pause");
            return;
        }

        if (!was_allowed && desired_active_.load(std::memory_order_acquire))
            (void)send_command(connection, "activate");
        if (pause_state_.resume_required()) {
            pause_state_.mark_resume_sent();
            (void)send_command(connection, "play");
        }
        apply_ring_gate();
    }

    void process_command(const Command &command, struct mg_connection *connection) {
        if (command.generation != generation_.load(std::memory_order_acquire)) return;
        switch (command.type) {
        case CommandType::menu_open:
        case CommandType::refresh:
            (void)send_command(connection, "get_auth_state");
            (void)send_command(connection, "get_state");
            break;
        case CommandType::retry_pairing:
            set_status(SPOTIFY_STATUS_PAIRING,
                       "Open Spotify on your phone and choose GTA6-FM · Premium required");
            (void)send_command(connection, "activate");
            (void)send_command(connection, "get_auth_state");
            break;
        case CommandType::load_context:
            {
                std::lock_guard<std::mutex> guard(state_lock_);
                local_request_uri_ = command.uri;
                state_.remote_context = 0;
                state_.shuffle = command.arg ? 1u : 0u;
            }
            ring_.set_active(false);
            ring_.flush();
            set_context_repeat(connection);
            (void)send_boolean_command(connection, "set_shuffle", "enabled", command.arg != 0);
            if (!send_context(connection, command.uri))
                set_status(SPOTIFY_STATUS_ERROR, "Spotify context command could not be sent");
            break;
        case CommandType::favorite:
            add_favorite(command.uri, command.arg != 0);
            break;
        case CommandType::active:
        case CommandType::pause:
            apply_transport(connection);
            break;
        case CommandType::next:
            (void)send_command(connection, "skip_next");
            apply_transport(connection);
            break;
        case CommandType::previous:
            (void)send_command(connection, "skip_prev");
            apply_transport(connection);
            break;
        case CommandType::shuffle:
            {
                std::lock_guard<std::mutex> guard(state_lock_);
                state_.shuffle = command.arg ? 1u : 0u;
            }
            (void)send_boolean_command(connection, "set_shuffle", "enabled", command.arg != 0);
            set_context_repeat(connection);
            break;
        }
    }

    void worker_loop() {
        (void)mg_init_library(0);
        load_lists();
        const bool storage_ready = ensure_storage();
        if (!storage_ready)
            set_status(SPOTIFY_STATUS_ERROR, "Spotify context storage could not be opened");
        else
            set_status(SPOTIFY_STATUS_DISCONNECTED,
                       "Starting the PS5 Spotify receiver when its runtime is installed");
        pcm_worker_ = std::thread(&Provider::pcm_loop, this);

        bool daemon_launch_attempted = false;
        bool awaiting_daemon = false;
        Clock::time_point daemon_start_deadline{};
        while (running_.load(std::memory_order_acquire)) {
            char error[256]{};
            ws_alive_.store(true, std::memory_order_release);
            struct mg_connection *connection = mg_connect_websocket_client(
                "127.0.0.1", kSoloistWsPort, 0, error, sizeof(error), "/", nullptr,
                &Provider::ws_data_handler, &Provider::ws_close_handler, this);
            if (!connection) {
                if (!ws_failure_logged_.exchange(true, std::memory_order_acq_rel))
                    log("Spotify Soloist local control WebSocket unavailable; retrying");
                ws_alive_.store(false, std::memory_order_release);
                transport_was_allowed_.store(false, std::memory_order_release);
                logged_in_.store(false, std::memory_order_release);
                const bool retry_launch = daemon_launch_requested_.exchange(
                    false, std::memory_order_acq_rel);
                const bool startup_pending = awaiting_daemon &&
                    Clock::now() < daemon_start_deadline;
                if (running_.load(std::memory_order_acquire) &&
                    should_launch_soloist(daemon_launch_attempted, retry_launch,
                                          startup_pending)) {
                    daemon_launch_attempted = true;
                    if (soloist_control_port_open()) {
                        set_status(SPOTIFY_STATUS_CONNECTING,
                            "Spotify receiver is running · reconnecting its local control link");
                    } else if (!storage_ready) {
                        set_status(SPOTIFY_STATUS_ERROR,
                            "Spotify private storage is unavailable · check its PS5 permissions");
                    } else {
                        set_status(SPOTIFY_STATUS_CONNECTING,
                            "Starting PipeWire and Spotify Soloist on PS5");
                        switch (launch_soloist_daemon(running_)) {
                        case DaemonLaunchResult::started:
                            awaiting_daemon = true;
                            daemon_start_deadline = Clock::now() + std::chrono::seconds(20);
                            set_status(SPOTIFY_STATUS_CONNECTING,
                                "Starting Spotify receiver on PS5 · waiting for local connection");
                            log("PipeWire and Spotify Soloist PS5 ELFs sent to local elfldr");
                            break;
                        case DaemonLaunchResult::configuration_failed:
                            set_status(SPOTIFY_STATUS_ERROR,
                                "Could not prepare private Spotify settings on PS5");
                            break;
                        case DaemonLaunchResult::missing_runtime:
                            set_status(SPOTIFY_STATUS_ERROR,
                                "Install qemu-x86_64-ps5.elf under /data/gta6-fm/spotify");
                            break;
                        case DaemonLaunchResult::invalid_runtime:
                            set_status(SPOTIFY_STATUS_ERROR,
                                "Spotify PS5 runtime ELF is invalid or exceeds 96 MiB");
                            break;
                        case DaemonLaunchResult::loader_unavailable:
                            set_status(SPOTIFY_STATUS_ERROR,
                                "PS5 elfldr is unavailable on localhost:9021");
                            break;
                        case DaemonLaunchResult::transfer_failed:
                            set_status(SPOTIFY_STATUS_ERROR,
                                "Could not send Spotify PS5 runtime to elfldr");
                            break;
                        case DaemonLaunchResult::pipewire_start_failed:
                            set_status(SPOTIFY_STATUS_ERROR,
                                "PipeWire did not start · check the PipeWire binary and GTA6-FM sink config");
                            break;
                        }
                    }
                } else if (awaiting_daemon && Clock::now() >= daemon_start_deadline) {
                    awaiting_daemon = false;
                    set_status(SPOTIFY_STATUS_ERROR,
                        "Spotify receiver did not start · check rootfs, API key, and PipeWire setup");
                }
                sleep_briefly(running_, 1500);
                continue;
            }

            daemon_launch_requested_.store(false, std::memory_order_release);
            ws_failure_logged_.store(false, std::memory_order_release);
            awaiting_daemon = false;
            transport_was_allowed_.store(false, std::memory_order_release);
            ws_connection_.store(connection, std::memory_order_release);
            log("Spotify Soloist local control WebSocket connected");
            set_status(SPOTIFY_STATUS_CONNECTING,
                       "Connected to Spotify Soloist · checking phone pairing");
            (void)send_command(connection, "get_auth_state");
            (void)send_command(connection, "get_state");
            set_context_repeat(connection);

            Clock::time_point last_transport = Clock::now();
            while (running_.load(std::memory_order_acquire) &&
                   ws_alive_.load(std::memory_order_acquire)) {
                Command command{};
                while (commands_.pop(command)) process_command(command, connection);

                /* State polling is local only; commands are sent only when
                   the desired transport state changes. No Spotify REST calls. */
                if (Clock::now() - last_transport >= std::chrono::milliseconds(50)) {
                    apply_transport(connection);
                    last_transport = Clock::now();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }

            ws_alive_.store(false, std::memory_order_release);
            transport_was_allowed_.store(false, std::memory_order_release);
            pause_state_.connection_lost();
            ws_connection_.store(nullptr, std::memory_order_release);
            mg_close_connection(connection);
            ring_.set_active(false);
            ring_.flush();
            if (running_.load(std::memory_order_acquire)) {
                set_status(SPOTIFY_STATUS_DISCONNECTED,
                           "Spotify Soloist disconnected · reconnecting on PS5");
                sleep_briefly(running_, 1500);
            }
        }

        ws_alive_.store(false, std::memory_order_release);
        pause_state_.connection_lost();
        struct mg_connection *connection = ws_connection_.exchange(nullptr,
            std::memory_order_acq_rel);
        if (connection) mg_close_connection(connection);
    }

    void run() noexcept {
        try {
            worker_loop();
        } catch (...) {
            set_status(SPOTIFY_STATUS_ERROR,
                       "Spotify Soloist provider stopped after an internal error");
            running_.store(false, std::memory_order_release);
        }
        running_.store(false, std::memory_order_release);
        ring_.set_active(false);
        ring_.flush();
    }

    void set_pcm_connected(bool connected) noexcept {
        const bool old = pcm_connected_.exchange(connected, std::memory_order_acq_rel);
        if (old == connected) return;
        last_audio_gate_open_.store(false, std::memory_order_release);
        ring_.set_active(false);
        ring_.flush();
        {
            std::lock_guard<std::mutex> guard(state_lock_);
            ++state_.audio_revision;
        }
        log(connected ? "Spotify Soloist PCM client connected"
                      : "Spotify Soloist PCM client disconnected");
        refresh_pcm_status();
    }

    void handle_pcm_event(const SoloistPcmWireParser::Event &event) noexcept {
        using Type = SoloistPcmWireParser::Type;
        switch (event.type) {
        case Type::Format:
            if (!pcm_format_seen_.exchange(true, std::memory_order_acq_rel)) {
                log("Spotify Soloist PCM format accepted: 44100 Hz stereo S16LE");
                refresh_pcm_status();
            }
            break;
        case Type::Pcm:
            if (!pcm_sample_seen_.exchange(true, std::memory_order_acq_rel)) {
                log(audio_allowed()
                    ? "Spotify Soloist first PCM samples received with GTA6-FM gate open"
                    : "Spotify Soloist first PCM samples received with GTA6-FM gate closed");
                refresh_pcm_status();
            }
            if (pcm_format_seen_.load(std::memory_order_acquire) &&
                audio_allowed() && event.payload_bytes % 4 == 0) {
                if (!ring_.push(event.payload, event.payload_bytes / 4)) {
                    if (!overrun_reported_.exchange(true, std::memory_order_acq_rel))
                        log("Spotify Soloist PCM ring full; dropping one bounded frame");
                } else {
                    overrun_reported_.store(false, std::memory_order_release);
                }
            }
            break;
        case Type::Pause:
            pcm_paused_.store(true, std::memory_order_release);
            apply_ring_gate();
            ring_.flush();
            break;
        case Type::Resume:
            pcm_paused_.store(false, std::memory_order_release);
            apply_ring_gate();
            break;
        case Type::Flush:
            ring_.flush();
            {
                std::lock_guard<std::mutex> guard(state_lock_);
                ++state_.audio_revision;
            }
            break;
        }
    }

    void pcm_loop() noexcept {
        int listener = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listener < 0) {
            log("Could not open the local Spotify PCM bridge socket");
            set_status(SPOTIFY_STATUS_ERROR, "Could not open the local Spotify PCM bridge");
            return;
        }
        int reuse = 1;
        (void)setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        const int flags = fcntl(listener, F_GETFL, 0);
        if (flags >= 0) (void)fcntl(listener, F_SETFL, flags | O_NONBLOCK);

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(kSoloistPcmPort);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 ||
            listen(listener, 1) != 0) {
            close(listener);
            log("Could not bind the local Spotify PCM bridge port 49328");
            set_status(SPOTIFY_STATUS_ERROR, "Local Spotify PCM bridge port is unavailable");
            return;
        }
        log("Spotify PCM bridge listening on localhost:49328");

        while (running_.load(std::memory_order_acquire)) {
            pollfd server{};
            server.fd = listener;
            server.events = POLLIN;
            const int ready = poll(&server, 1, kSocketPollMs);
            if (ready <= 0 || !(server.revents & POLLIN)) continue;

            sockaddr_in peer{};
            socklen_t peer_length = sizeof(peer);
            int client = accept(listener, reinterpret_cast<sockaddr *>(&peer), &peer_length);
            if (client < 0) continue;
            int receive_buffer = 64 * 1024;
            (void)setsockopt(client, SOL_SOCKET, SO_RCVBUF,
                             &receive_buffer, sizeof(receive_buffer));
            const int client_flags = fcntl(client, F_GETFL, 0);
            if (client_flags >= 0) (void)fcntl(client, F_SETFL, client_flags | O_NONBLOCK);

            SoloistPcmWireParser parser;
            pcm_format_seen_.store(false, std::memory_order_release);
            pcm_sample_seen_.store(false, std::memory_order_release);
            last_audio_gate_open_.store(false, std::memory_order_release);
            set_pcm_connected(true);
            while (running_.load(std::memory_order_acquire)) {
                pollfd stream{};
                stream.fd = client;
                stream.events = POLLIN;
                const int result = poll(&stream, 1, kSocketPollMs);
                if (result == 0) continue;
                if (result < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (stream.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
                if (!(stream.revents & POLLIN)) continue;
                std::array<std::uint8_t, kSocketReadBytes> buffer{};
                const ssize_t count = recv(client, buffer.data(), buffer.size(), 0);
                if (count == 0) break;
                if (count < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
                    break;
                }
                const auto status = parser.feed(buffer.data(), static_cast<std::size_t>(count),
                    [this](const SoloistPcmWireParser::Event &event) {
                        handle_pcm_event(event);
                    });
                if (status != SoloistPcmWireParser::Status::Ok) {
                    log("Spotify Soloist PCM bridge sent an invalid bounded frame");
                    break;
                }
            }
            if (!pcm_sample_seen_.load(std::memory_order_acquire))
                log("Spotify Soloist PCM client closed before sending audio samples");
            close(client);
            pcm_format_seen_.store(false, std::memory_order_release);
            pcm_sample_seen_.store(false, std::memory_order_release);
            pcm_paused_.store(true, std::memory_order_release);
            ring_.set_active(false);
            ring_.flush();
            set_pcm_connected(false);
        }
        close(listener);
    }

    std::string data_dir_;
    std::string favorites_path_;
    std::string recent_path_;
    std::atomic<spotify_provider_log_fn> logger_{nullptr};
    std::atomic<bool> running_{false};
    std::atomic<std::uint32_t> generation_{0};
    std::atomic<bool> desired_active_{false};
    std::atomic<bool> desired_paused_{true};
    std::atomic<bool> desired_shuffle_{false};
    SoloistPauseState pause_state_;
    std::atomic<bool> awaiting_track_change_{false};
    std::atomic<bool> state_playing_{false};
    std::atomic<bool> logged_in_{false};
    std::atomic<bool> authenticated_once_{false};
    std::atomic<bool> ws_alive_{false};
    std::atomic<bool> ws_failure_logged_{false};
    std::atomic<bool> pcm_connected_{false};
    std::atomic<bool> pcm_format_seen_{false};
    std::atomic<bool> pcm_sample_seen_{false};
    std::atomic<bool> pcm_paused_{true};
    std::atomic<bool> last_audio_gate_open_{false};
    std::atomic<bool> overrun_reported_{false};
    std::atomic<bool> transport_was_allowed_{false};
    std::atomic<bool> daemon_launch_requested_{false};
    std::atomic<struct mg_connection *> ws_connection_{nullptr};
    CommandRing commands_;
    PcmBlockRing ring_;
    std::thread worker_;
    std::thread pcm_worker_;
    std::mutex lifecycle_lock_;
    std::mutex state_lock_;
    spotify_provider_snapshot state_{};
    std::vector<ContextRecord> recent_;
    std::vector<ContextRecord> favorites_;
    std::string local_request_uri_;
    std::string current_context_uri_;
    std::string current_track_uri_;
    std::array<char, kMaxWsMessage> ws_message_{};
    std::size_t ws_message_used_ = 0;
    bool ws_fragmenting_ = false;
};

Provider g_provider;

} // namespace
} // namespace gta6fm::spotify

extern "C" {

int spotify_provider_start(const char *data_dir, spotify_provider_log_fn logger) {
    try { return gta6fm::spotify::g_provider.start(data_dir, logger); }
    catch (...) { return -1; }
}

void spotify_provider_shutdown(void) {
    try { gta6fm::spotify::g_provider.shutdown(); } catch (...) {}
}

void spotify_provider_menu_open(void) {
    (void)gta6fm::spotify::g_provider.enqueue(gta6fm::spotify::CommandType::menu_open);
}

void spotify_provider_refresh(void) {
    (void)gta6fm::spotify::g_provider.enqueue(gta6fm::spotify::CommandType::refresh);
}

void spotify_provider_retry_pairing(void) {
    gta6fm::spotify::g_provider.retry_pairing();
}

int spotify_provider_select_context(const char *uri, int shuffle) {
    try { return gta6fm::spotify::g_provider.select_context(uri, shuffle != 0) ? 0 : -1; }
    catch (...) { return -1; }
}

int spotify_provider_favorite(const char *uri, int favorite) {
    if (!uri || !uri[0]) return -1;
    return gta6fm::spotify::g_provider.favorite(uri, favorite != 0) ? 0 : -1;
}

void spotify_provider_set_active(int active) {
    gta6fm::spotify::g_provider.set_active(active != 0);
}

void spotify_provider_set_paused(int paused) {
    gta6fm::spotify::g_provider.set_paused(paused != 0);
}

void spotify_provider_next(void) { gta6fm::spotify::g_provider.next(); }
void spotify_provider_previous(void) { gta6fm::spotify::g_provider.previous(); }
void spotify_provider_set_shuffle(int shuffle) {
    gta6fm::spotify::g_provider.set_shuffle(shuffle != 0);
}

size_t spotify_provider_read_pcm(int16_t *stereo, size_t max_frames) {
    return gta6fm::spotify::g_provider.read_pcm(stereo, max_frames);
}

void spotify_provider_get_snapshot(spotify_provider_snapshot *snapshot) {
    gta6fm::spotify::g_provider.snapshot(snapshot);
}

} // extern "C"
