/*
 * GTA6-FM Spotify provider. Connect/authentication and network work run on
 * this worker; the TrackPlayer callback only copies decoded S16 into a bounded
 * ring. GTA6-FM's existing radio thread remains the only sink producer.
 */
// SPDX-License-Identifier: GPL-3.0-or-later
#include "spotify_provider.h"

#include "spotify_core.hpp"
#include "spotify_pairing.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <stdexcept>
#include <thread>
#include <unistd.h>
#include <vector>
#include <sys/stat.h>

#include "AccessKeyFetcher.h"
#include "BellLogger.h"
#include "CDNAudioFile.h"
#include "ConstantParameters.h"
#include "CSpotContext.h"
#include "HTTPClient.h"
#include "LoginBlob.h"
#include "SpircHandler.h"
#include "TrackPlayer.h"
#include "TrackQueue.h"
#include "nlohmann/json.hpp"
#include "service/home.hpp"

namespace gta6fm::spotify {
void provider_log(const char *message);
namespace {

using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;

constexpr std::size_t kCommandCap = 32;
constexpr std::size_t kMaxTracks = 2048;
constexpr std::size_t kQueueWindow = 100;
constexpr std::size_t kAppendThreshold = 24;
constexpr std::size_t kMaxHttpBody = 8 * 1024 * 1024;
const char *const kClientId = cspot::clientId;
constexpr const char *kSpclient = "https://spclient.wg.spotify.com/";

std::mutex g_cspot_error_mutex;
std::map<std::string, bool> g_cspot_error_sites;
std::atomic<bool> g_login5_invalid_credentials{false};
std::atomic<bool> g_audio_key_denied{false};

const char *login5_error_name(int code) noexcept {
    switch (code) {
    case 0: return "UNKNOWN_ERROR";
    case 1: return "INVALID_CREDENTIALS";
    case 2: return "BAD_REQUEST";
    case 3: return "UNSUPPORTED_LOGIN_PROTOCOL";
    case 4: return "TIMEOUT";
    case 5: return "UNKNOWN_IDENTIFIER";
    case 6: return "TOO_MANY_ATTEMPTS";
    case 7: return "INVALID_PHONENUMBER";
    case 8: return "TRY_AGAIN_LATER";
    default: return "UNKNOWN_CODE";
    }
}

class RedactedCSpotLogger final : public bell::AbstractLogger {
public:
    void debug(std::string, int, std::string, const char *, ...) override {}
    void error(std::string filename, int line, std::string, const char *format, ...) override {
        int login5_code = -1;
        if (filename.find("AccessKeyFetcher.cpp") != std::string::npos && format &&
            std::strcmp(format, "login5 error %d (%d/%d)") == 0) {
            std::va_list args;
            va_start(args, format);
            login5_code = va_arg(args, int);
            va_end(args);
        }
        if (filename.find("TrackQueue.cpp") != std::string::npos && format &&
            std::strcmp(format, "Failed to get audio key") == 0)
            g_audio_key_denied.store(true, std::memory_order_release);
        if (login5_code == 1)
            g_login5_invalid_credentials.store(true, std::memory_order_release);
        std::string site = filename + ":" + std::to_string(line);
        if (login5_code >= 0)
            site += ":login5:" + std::to_string(login5_code);
        {
            std::lock_guard<std::mutex> guard(g_cspot_error_mutex);
            if (g_cspot_error_sites.find(site) != g_cspot_error_sites.end()) return;
            if (g_cspot_error_sites.size() >= 64) return;
            g_cspot_error_sites.emplace(std::move(site), true);
        }
        const char *component = "CSpot";
        if (filename.find("TrackQueue.cpp") != std::string::npos) component = "TrackQueue";
        else if (filename.find("TrackPlayer.cpp") != std::string::npos) component = "TrackPlayer";
        else if (filename.find("CDNAudioFile.cpp") != std::string::npos) component = "CDN audio";
        else if (filename.find("SpircHandler.cpp") != std::string::npos) component = "Connect handler";
        else if (filename.find("AccessKeyFetcher.cpp") != std::string::npos) component = "AccessKeyFetcher";
        else if (filename.find("MercurySession.cpp") != std::string::npos) component = "Mercury session";
        else if (filename.find("ShannonConnection.cpp") != std::string::npos) component = "Shannon connection";
        else if (filename.find("PlainConnection.cpp") != std::string::npos) component = "network connection";
        char message[176];
        if (login5_code >= 0)
            std::snprintf(message, sizeof(message),
                "Spotify diagnostic: AccessKeyFetcher login5 error %s (line %d)",
                login5_error_name(login5_code), line);
        else
            std::snprintf(message, sizeof(message),
                "Spotify diagnostic: redacted CSpot error in %s at line %d",
                component, line);
        provider_log(message);
    }
    void info(std::string, int, std::string, const char *, ...) override {}
};

RedactedCSpotLogger g_redacted_cspot_logger;

void ensure_cspot_logger() noexcept {
    /* Never forward CSpot format strings or arguments: some contain tokens,
       URLs, track IDs, or account data. Errors are reduced to source + line. */
    bell::bellGlobalLogger = &g_redacted_cspot_logger;
}

enum class CommandType : std::uint32_t {
    menu_open, refresh, retry_pairing, load_context, favorite, active,
    pause, next, previous, shuffle, track_reached, remote_load
};

struct Command {
    CommandType type{};
    std::int32_t arg = 0;
    std::uint32_t generation = 0;
    char uri[SPOTIFY_URI_BYTES]{};
};

class CommandRing {
public:
    CommandRing() noexcept {
        for (std::uint32_t i = 0; i < kCommandCap; ++i)
            commands_[i].sequence.store(i, std::memory_order_relaxed);
    }

    bool push(const Command &command) noexcept {
        std::uint32_t pos = write_.load(std::memory_order_relaxed);
        Cell *cell = nullptr;
        for (;;) {
            cell = &commands_[pos % kCommandCap];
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
        Cell &cell = commands_[pos % kCommandCap];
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
    std::array<Cell, kCommandCap> commands_{};
    alignas(64) std::atomic<std::uint32_t> write_{0};
    std::uint32_t read_ = 0; // single provider-worker consumer
};

struct Reply {
    int status = 0;
    std::string body;
};

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

void copy_text(char *dst, std::size_t cap, const std::string &src) {
    if (!dst || !cap) return;
    const std::size_t n = std::min(cap - 1, src.size());
    std::memcpy(dst, src.data(), n);
    dst[n] = 0;
}

std::string lower(std::string value) {
    for (char &c : value)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    return value;
}

bool valid_context_uri(const std::string &uri) {
    const std::size_t prefix = uri.rfind("spotify:album:", 0) == 0 ? 14 :
                               uri.rfind("spotify:playlist:", 0) == 0 ? 17 : 0;
    if (!prefix || uri.size() <= prefix || uri.size() >= SPOTIFY_URI_BYTES) return false;
    for (std::size_t i = prefix; i < uri.size(); ++i) {
        const char c = uri[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == ':' || c == '_' || c == '-'))
            return false;
    }
    return true;
}

bool valid_track_uri(const std::string &uri) {
    const std::size_t prefix = uri.rfind("spotify:track:", 0) == 0 ? 14 :
                               uri.rfind("spotify:episode:", 0) == 0 ? 16 : 0;
    if (!prefix || uri.size() <= prefix || uri.size() >= SPOTIFY_URI_BYTES) return false;
    for (std::size_t i = prefix; i < uri.size(); ++i) {
        const char c = uri[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == ':' || c == '_' || c == '-'))
            return false;
    }
    return true;
}

std::string leaf_name(const std::string &uri) {
    const std::size_t at = uri.rfind(':');
    return at == std::string::npos ? uri : uri.substr(at + 1);
}

class Provider {
public:
    Provider() { state_.remote_context = 1; }

    ~Provider() { shutdown(); }

    void external_log(const char *message) { log(message); }

    int start(const char *dir, spotify_provider_log_fn logger) {
        std::lock_guard<std::mutex> lifecycle_guard(lifecycle_lock_);
        try {
            if (running_.load(std::memory_order_acquire)) return 0;
            if (worker_.joinable()) worker_.join();
            legacy_audio_unavailable_.store(false, std::memory_order_release);
            g_audio_key_denied.store(false, std::memory_order_release);
            data_dir_ = dir && dir[0] ? dir : "/data/gta6-fm";
            logger_.store(logger, std::memory_order_release);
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
        std::lock_guard<std::mutex> lifecycle_guard(lifecycle_lock_);
        running_.store(false, std::memory_order_release);
        ring_.set_active(false);
        ring_.flush();
        if (worker_.joinable()) worker_.join();
    }

    bool enqueue(CommandType type, int arg = 0, const char *uri = nullptr) {
        Command command{};
        command.type = type;
        command.arg = arg;
        command.generation = generation_.load(std::memory_order_acquire);
        if (!running_.load(std::memory_order_acquire)) return false;
        if (uri) {
            const std::size_t n = std::strlen(uri);
            if (!n || n >= sizeof(command.uri)) return false;
            std::memcpy(command.uri, uri, n);
        }
        return commands_.push(command);
    }

    bool enqueue_track_reached(std::string_view identifier) noexcept {
        if (identifier.empty() || identifier.size() >= SPOTIFY_URI_BYTES ||
            !running_.load(std::memory_order_acquire))
            return false;
        Command command{};
        command.type = CommandType::track_reached;
        command.generation = generation_.load(std::memory_order_acquire);
        std::memcpy(command.uri, identifier.data(), identifier.size());
        return commands_.push(command);
    }

    void set_active(bool active) {
        const bool was_active = desired_active_.exchange(active, std::memory_order_acq_rel);
        if (was_active == active) return;
        transport_dirty_.store(true, std::memory_order_release);
        if (!active) {
            ring_.set_active(false);
            ring_.flush();
            invalidate_audio();
        }
        enqueue(CommandType::active, active ? 1 : 0);
    }
    void set_paused(bool paused) {
        const bool was_paused = desired_paused_.exchange(paused, std::memory_order_acq_rel);
        if (was_paused == paused) return;
        transport_dirty_.store(true, std::memory_order_release);
        if (paused) {
            ring_.set_active(false);
            ring_.flush();
            invalidate_audio();
        }
        enqueue(CommandType::pause, paused ? 1 : 0);
    }
    bool select(const char *uri, bool shuffle) {
        /* Keep the old producer gated until the worker has stopped it and
           installed the new context. */
        desired_active_.store(true, std::memory_order_release);
        transport_dirty_.store(true, std::memory_order_release);
        ring_.set_active(false);
        ring_.flush();
        invalidate_audio();
        desired_shuffle_.store(shuffle, std::memory_order_release);
        return enqueue(CommandType::active, 0) &&
               enqueue(CommandType::load_context, shuffle ? 1 : 0, uri);
    }
    void next() {
        ring_.set_active(false);
        ring_.flush();
        invalidate_audio();
        transport_dirty_.store(true, std::memory_order_release);
        enqueue(CommandType::next);
    }
    void previous() {
        ring_.set_active(false);
        ring_.flush();
        invalidate_audio();
        transport_dirty_.store(true, std::memory_order_release);
        enqueue(CommandType::previous);
    }
    void set_shuffle(bool shuffle) {
        desired_shuffle_.store(shuffle, std::memory_order_release);
        transport_dirty_.store(true, std::memory_order_release);
        ring_.set_active(false);
        ring_.flush();
        invalidate_audio();
        enqueue(CommandType::shuffle, shuffle ? 1 : 0);
    }
    void favorite(const char *uri, bool favorite) { enqueue(CommandType::favorite, favorite ? 1 : 0, uri); }
    std::size_t read_pcm(std::int16_t *out, std::size_t max_frames) { return ring_.pop(out, max_frames); }
    void get_snapshot(spotify_provider_snapshot *out) {
        if (!out) return;
        std::lock_guard<std::mutex> guard(state_lock_);
        *out = state_;
    }

private:
    struct RecentItem {
        std::string uri;
        std::string name;
        std::uint32_t kind = 0;
    };

    void log(const char *message) {
        const auto logger = logger_.load(std::memory_order_acquire);
        if (logger) logger(message);
    }

    void set_status(std::uint32_t status, const std::string &detail) {
        if (legacy_audio_unavailable_.load(std::memory_order_acquire) &&
            status != SPOTIFY_STATUS_ERROR)
            return;
        std::lock_guard<std::mutex> guard(state_lock_);
        state_.status = status;
        copy_text(state_.detail, sizeof(state_.detail), detail);
    }

    void set_remote_context(bool remote) {
        std::lock_guard<std::mutex> guard(state_lock_);
        state_.remote_context = remote ? 1u : 0u;
    }

    void set_failure_status(const char *detail) noexcept {
        try {
            std::lock_guard<std::mutex> guard(state_lock_);
            state_.status = SPOTIFY_STATUS_ERROR;
            const std::size_t n = std::min<std::size_t>(sizeof(state_.detail) - 1,
                detail ? std::strlen(detail) : 0);
            if (n) std::memcpy(state_.detail, detail, n);
            state_.detail[n] = 0;
            state_.playing = 0;
            state_.paused = 1;
            state_.track[0] = 0;
            state_.artist[0] = 0;
            ++state_.audio_revision;
            if (state_.audio_revision == 0) ++state_.audio_revision;
        } catch (...) {
            /* Preserve the C ABI and let local playback continue on failure. */
        }
    }

    void set_connection_failure(const std::string &detail) {
        const LinkState next = connection_failure_state(
            credentials_available_.load(std::memory_order_acquire), false);
        set_status(next == LinkState::Pairing ? SPOTIFY_STATUS_PAIRING
                                               : SPOTIFY_STATUS_DISCONNECTED,
                   detail);
    }

    void set_track(const std::string &track, const std::string &artist) {
        std::lock_guard<std::mutex> guard(state_lock_);
        copy_text(state_.track, sizeof(state_.track), track);
        copy_text(state_.artist, sizeof(state_.artist), artist);
        ++state_.audio_revision;
        if (state_.audio_revision == 0) ++state_.audio_revision;
    }

    void invalidate_audio() {
        std::lock_guard<std::mutex> guard(state_lock_);
        ++state_.audio_revision;
        if (state_.audio_revision == 0) ++state_.audio_revision;
    }

    void set_playing(bool playing, bool paused) {
        std::lock_guard<std::mutex> guard(state_lock_);
        state_.playing = playing ? 1u : 0u;
        state_.paused = paused ? 1u : 0u;
    }

    void publish_lists() {
        std::lock_guard<std::mutex> guard(state_lock_);
        ++state_.lists_revision;
        if (state_.lists_revision == 0) ++state_.lists_revision;
        state_.recent_count = static_cast<std::uint32_t>(
            std::min<std::size_t>(recent_.size(), SPOTIFY_CONTEXT_CAP));
        state_.favorite_count = static_cast<std::uint32_t>(
            std::min<std::size_t>(favorites_.size(), SPOTIFY_CONTEXT_CAP));
        std::memset(state_.recent, 0, sizeof(state_.recent));
        std::memset(state_.favorites, 0, sizeof(state_.favorites));
        for (std::size_t i = 0; i < state_.recent_count; ++i) {
            copy_text(state_.recent[i].uri, sizeof(state_.recent[i].uri), recent_[i].uri);
            copy_text(state_.recent[i].name, sizeof(state_.recent[i].name), recent_[i].name);
            state_.recent[i].kind = recent_[i].kind;
        }
        for (std::size_t i = 0; i < state_.favorite_count; ++i) {
            copy_text(state_.favorites[i].uri, sizeof(state_.favorites[i].uri), favorites_[i].uri);
            copy_text(state_.favorites[i].name, sizeof(state_.favorites[i].name), favorites_[i].name);
            state_.favorites[i].kind = favorites_[i].kind;
        }
    }

    std::string credential_path() const { return data_dir_ + "/spotify/credentials.json"; }
    std::string favorites_path() const { return data_dir_ + "/spotify/favorites.txt"; }

    bool ensure_storage() {
        if (mkdir(data_dir_.c_str(), 0700) != 0 && errno != EEXIST) return false;
        const std::string dir = data_dir_ + "/spotify";
        if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) return false;
        struct stat st{};
        if (lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) ||
            chmod(dir.c_str(), 0700) != 0)
            return false;
        return lstat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode) &&
            (st.st_mode & 0777) == 0700;
    }

    bool read_private_file(const std::string &path, std::string &text, std::size_t limit) {
        const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) return false;
        struct stat st{};
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
            static_cast<std::uint64_t>(st.st_size) > limit) {
            close(fd);
            return false;
        }
        try {
            text.resize(static_cast<std::size_t>(st.st_size));
        } catch (...) {
            close(fd);
            text.clear();
            return false;
        }
        std::size_t offset = 0;
        while (offset < text.size()) {
            const ssize_t n = read(fd, &text[offset], text.size() - offset);
            if (n <= 0) { close(fd); text.clear(); return false; }
            offset += static_cast<std::size_t>(n);
        }
        close(fd);
        return true;
    }

    bool write_private_file(const std::string &path, const std::string &text) {
        const std::string temp = path + ".new";
        const int fd = open(temp.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_NOFOLLOW, 0600);
        if (fd < 0) return false;
        (void)fchmod(fd, 0600);
        std::size_t offset = 0;
        while (offset < text.size()) {
            const ssize_t n = write(fd, text.data() + offset, text.size() - offset);
            if (n <= 0) { close(fd); unlink(temp.c_str()); return false; }
            offset += static_cast<std::size_t>(n);
        }
        const int sync_rc = fsync(fd);
        const int close_rc = close(fd);
        const bool ok = sync_rc == 0 && close_rc == 0 && rename(temp.c_str(), path.c_str()) == 0;
        if (!ok) unlink(temp.c_str());
        else (void)chmod(path.c_str(), 0600);
        return ok;
    }

    std::shared_ptr<cspot::LoginBlob> read_saved_login() {
        std::string json;
        if (!read_private_file(credential_path(), json, 64 * 1024)) return nullptr;
        try {
            auto blob = std::make_shared<cspot::LoginBlob>("GTA6-FM");
            blob->loadJson(json);
            if (blob->username.empty() || blob->authData.empty()) throw std::runtime_error("incomplete credentials");
            return blob;
        } catch (...) {
            unlink(credential_path().c_str());
            return nullptr;
        }
    }

    bool save_login(const std::string &json) {
        if (json.empty() || json.size() > 64 * 1024) return false;
        return write_private_file(credential_path(), json);
    }

    std::string uri_name(const std::string &uri) const {
        for (const auto &item : recent_) if (item.uri == uri) return item.name;
        return leaf_name(uri);
    }

    void load_favorites() {
        favorites_.clear();
        std::string text;
        if (read_private_file(favorites_path(), text, 8192)) {
            std::size_t start = 0;
            while (start < text.size() && favorites_.size() < SPOTIFY_CONTEXT_CAP) {
                const std::size_t end = text.find('\n', start);
                const std::string uri = text.substr(start, end == std::string::npos ? end : end - start);
                start = end == std::string::npos ? text.size() : end + 1;
                if (!valid_context_uri(uri)) continue;
                if (std::none_of(favorites_.begin(), favorites_.end(), [&](const RecentItem &x) { return x.uri == uri; }))
                    favorites_.push_back({uri, uri_name(uri), uri.rfind("spotify:album:", 0) == 0 ? SPOTIFY_CONTEXT_ALBUM : SPOTIFY_CONTEXT_PLAYLIST});
            }
        }
        publish_lists();
    }

    void write_favorites() {
        std::string text;
        for (const auto &item : favorites_) text += item.uri + "\n";
        if (!write_private_file(favorites_path(), text)) log("Could not save Spotify favorites");
        publish_lists();
    }

    void set_favorite(const std::string &uri, bool favorite) {
        if (!valid_context_uri(uri)) return;
        auto found = std::find_if(favorites_.begin(), favorites_.end(), [&](const RecentItem &x) { return x.uri == uri; });
        if (favorite) {
            if (found == favorites_.end() && favorites_.size() < SPOTIFY_CONTEXT_CAP) {
                const auto recent = std::find_if(recent_.begin(), recent_.end(), [&](const RecentItem &x) { return x.uri == uri; });
                favorites_.push_back(recent != recent_.end() ? *recent : RecentItem{
                    uri, uri_name(uri), uri.rfind("spotify:album:", 0) == 0 ? SPOTIFY_CONTEXT_ALBUM : SPOTIFY_CONTEXT_PLAYLIST});
            }
        } else if (found != favorites_.end()) {
            favorites_.erase(found);
        }
        write_favorites();
    }

    Reply spclient_call(cspot::AccessKeyFetcher &keys, const std::string &path,
                        const char *accept, const std::string *body = nullptr) {
        Reply reply;
        try {
            auto request = [&](const std::string &token) {
                bell::HTTPClient::Headers headers{{"Authorization", "Bearer " + token}};
                if (accept) headers.push_back({"Accept", accept});
                if (body) {
                    headers.push_back({"Content-Type", "application/protobuf"});
                    return bell::HTTPClient::post(kSpclient + path, headers,
                        std::vector<std::uint8_t>(body->begin(), body->end()));
                }
                return bell::HTTPClient::get(kSpclient + path, headers);
            };
            std::string token = keys.getAccessKey();
            if (token.empty()) return reply;
            auto response = request(token);
            if (!response) return reply;
            if (response->statusCode() == 401) {
                keys.updateAccessKey();
                token = keys.getAccessKey();
                if (token.empty()) return reply;
                response = request(token);
                if (!response) return reply;
            }
            /* HTTPClient::body() allocates contentLength() bytes. Reject an
               oversized response before asking it to allocate/read the body. */
            if (response->hasContentLength() && response->contentLength() > kMaxHttpBody) {
                log("Spotify response exceeded the provider's memory limit");
                return reply;
            }
            reply.status = response->statusCode();
            reply.body = std::string(response->body());
            if (reply.body.size() > kMaxHttpBody) {
                reply.body.clear();
                reply.status = 0;
            }
        } catch (...) {
            log("Spotify request failed; the radio worker remains available");
        }
        return reply;
    }

    void refresh_recent() {
        if (!ctx_) { refresh_pending_ = true; return; }
        cspot::AccessKeyFetcher keys(ctx_);
        const Reply home = spclient_call(keys,
            "casita/v1/home/default?timezone=UTC&locale=en&mobile-only-dsa-enabled=false",
            "application/protobuf");
        if (home.status != 200) {
            if (home.status == 401) reauthorize("Spotify login expired; pair this PS5 again");
            else set_connection_failure("Spotify recent contexts are unavailable");
            return;
        }
        const auto sections = service::home::parse_home(home.body);
        std::vector<std::string> uris;
        std::vector<std::string> recent_tracks;
        /* Spot5 Home exposes the recent-context shelf in service order, newest first. */
        for (const auto &section : sections) {
            const std::string title = lower(section.title);
            if (title.find("recent") == std::string::npos && title.find("played") == std::string::npos)
                continue;
            for (const auto &uri : section.uris) {
                if ((uri.rfind("spotify:album:", 0) == 0 || uri.rfind("spotify:playlist:", 0) == 0) &&
                    std::find(uris.begin(), uris.end(), uri) == uris.end())
                    uris.push_back(uri);
                else if (valid_track_uri(uri) &&
                         std::find(recent_tracks.begin(), recent_tracks.end(), uri) == recent_tracks.end() &&
                         recent_tracks.size() < 64)
                    recent_tracks.push_back(uri);
                if (uris.size() >= SPOTIFY_CONTEXT_CAP) break;
            }
            if (!uris.empty() || !recent_tracks.empty()) break;
        }
        if (uris.empty() && !recent_tracks.empty()) {
            /* If Home returns only tracks, use the newest occurrence of each
               album in that ordered shelf as its recency timestamp. */
            const std::string country = ctx_->session->getCountryCode();
            const std::string market = country.size() == 2 ? country : "US";
            const std::string request = service::home::metadata_request(
                recent_tracks, market, {service::home::kTrackV4});
            const Reply metadata = spclient_call(keys, "extended-metadata/v0/extended-metadata",
                                                 "application/protobuf", &request);
            if (metadata.status == 401) {
                reauthorize("Spotify login expired; pair this PS5 again");
                return;
            }
            if (metadata.status != 200) {
                set_connection_failure("Spotify track details are temporarily unavailable");
                return;
            }
            std::map<std::string, screens::TrackRow> tracks;
            service::home::parse_tracks(metadata.body, tracks);
            for (const auto &track_uri : recent_tracks) {
                const auto found = tracks.find(track_uri);
                if (found == tracks.end() || found->second.album_uri.empty()) continue;
                const std::string &album_uri = found->second.album_uri;
                if (album_uri.rfind("spotify:album:", 0) == 0 &&
                    std::find(uris.begin(), uris.end(), album_uri) == uris.end())
                    uris.push_back(album_uri);
                if (uris.size() >= SPOTIFY_CONTEXT_CAP) break;
            }
        }
        std::vector<RecentItem> fresh;
        if (!uris.empty()) {
            const std::string country = ctx_->session->getCountryCode();
            const std::string market = country.size() == 2 ? country : "US";
            const std::string request = service::home::metadata_request(uris, market);
            const Reply metadata = spclient_call(keys, "extended-metadata/v0/extended-metadata",
                                                 "application/protobuf", &request);
            if (metadata.status == 401) {
                reauthorize("Spotify login expired; pair this PS5 again");
                return;
            }
            if (metadata.status != 200) {
                set_connection_failure("Spotify context details are temporarily unavailable");
                return;
            }
            service::home::Entities entities;
            service::home::parse_traits(metadata.body, entities, static_cast<std::int64_t>(now_ms()));
            for (const auto &uri : uris) {
                const auto entity = entities.find(uri);
                if (entity == entities.end()) continue;
                std::uint32_t kind = 0;
                if (entity->second.type == "Album") kind = SPOTIFY_CONTEXT_ALBUM;
                else if (entity->second.type == "Playlist") kind = SPOTIFY_CONTEXT_PLAYLIST;
                if (!kind) continue;
                fresh.push_back({uri, entity->second.title.empty() ? leaf_name(uri) : entity->second.title, kind});
            }
        }
        recent_ = std::move(fresh);
        for (auto &favorite : favorites_) favorite.name = uri_name(favorite.uri);
        publish_lists();
        set_status(SPOTIFY_STATUS_READY, recent_.empty()
            ? "Connected · no recent album or playlist contexts found"
            : "Connected · recent Spotify contexts updated");
    }

    bool resolve_context(const std::string &uri, std::vector<std::string> &tracks) {
        if (!ctx_ || !valid_context_uri(uri)) return false;
        cspot::AccessKeyFetcher keys(ctx_);
        const Reply reply = spclient_call(keys, "context-resolve/v1/" + uri, nullptr);
        if (reply.status == 401) {
            reauthorize("Spotify login expired; pair this PS5 again");
            return false;
        }
        if (reply.status != 200 || reply.body.size() > 8 * 1024 * 1024) {
            if (reply.status == 0)
                set_connection_failure("Spotify context is temporarily unavailable");
            else
                set_status(SPOTIFY_STATUS_ERROR, reply.status == 403
                    ? "Spotify Premium is required to play this context"
                    : "Could not load this Spotify context");
            return false;
        }
        const Json json = Json::parse(reply.body, nullptr, false);
        if (!json.is_object() || !json.contains("pages") || !json["pages"].is_array()) return false;
        for (const auto &page : json["pages"]) {
            if (!page.is_object()) continue;
            const auto list = page.find("tracks");
            if (list == page.end() || !list->is_array()) continue;
            for (const auto &track : *list) {
                if (!track.is_object()) continue;
                const auto track_uri_value = track.find("uri");
                if (track_uri_value == track.end() || !track_uri_value->is_string()) continue;
                const std::string track_uri = track_uri_value->get<std::string>();
                if (valid_track_uri(track_uri))
                    tracks.push_back(track_uri);
                if (tracks.size() >= kMaxTracks) break;
            }
            if (tracks.size() >= kMaxTracks) break;
        }
        return !tracks.empty();
    }

    void set_track_event(const cspot::TrackInfo &info) {
        played_track_.store(true, std::memory_order_release);
        set_track(info.name, info.artist);
        set_playing(true, desired_paused_.load(std::memory_order_acquire));
        set_status(SPOTIFY_STATUS_READY, "Playing Spotify Premium audio");
    }

    void attach_session(const std::shared_ptr<cspot::LoginBlob> &blob) {
        if (!blob) return;
        set_status(SPOTIFY_STATUS_CONNECTING, "Connecting to Spotify");
        std::shared_ptr<cspot::Context> context;
        std::shared_ptr<cspot::SpircHandler> handler;
        const char *stage = "create Connect context";
        log("Spotify diagnostic: pairing login accepted; attaching Connect session");
        try {
            log("Spotify diagnostic: creating Connect context");
            context = cspot::Context::createFromBlob(blob);
            log("Spotify diagnostic: Connect context created");
            context->config.clientId = kClientId;
            context->config.volume = 65535;
            context->config.audioFormat = AudioFormat::AudioFormat_OGG_VORBIS_320;

            stage = "connect to Spotify access point";
            log("Spotify diagnostic: connecting to Spotify access point");
            context->session->connectWithRandomAp();

            stage = "authenticate Connect session";
            log("Spotify diagnostic: authenticating Connect session");
            context->config.authData = context->session->authenticate(blob);
            if (context->config.authData.empty()) {
                log("Spotify diagnostic: Spotify rejected the paired login");
                context->session->disconnect();
                reauthorize("Spotify rejected the saved login; pair this PS5 again");
                return;
            }

            stage = "save refreshed credentials";
            const std::string saved = context->getCredentialsJson();
            if (!save_login(saved)) log("Could not save refreshed Spotify credentials");

            stage = "construct Connect playback handler";
            log("Spotify diagnostic: constructing Connect playback handler");
            handler = std::make_shared<cspot::SpircHandler>(context);
            log("Spotify diagnostic: Connect playback handler constructed");

            /* Match CSpot/Spot5 startup order: install the Mercury-ready
               callback before starting its worker, so a fast connection
               cannot be established before SpircHandler subscribes. */
            stage = "start Connect session worker";
            log("Spotify diagnostic: starting Connect session worker");
            if (!context->session->start())
                throw std::runtime_error("Could not start Spotify session worker");
            log("Spotify diagnostic: Connect session worker started");

            stage = "register Spotify audio callback";
            handler->getTrackPlayer()->setDataCallback(
                [this](std::uint8_t *data, std::size_t bytes,
                       std::string_view identifier) -> std::size_t {
                    if (bytes % 4 != 0) {
                        set_status(SPOTIFY_STATUS_ERROR,
                            "Spotify decoder returned a non-stereo PCM block");
                        return bytes; // drop malformed output instead of pinning the decoder loop
                    }
                    thread_local std::array<char, SPOTIFY_URI_BYTES> current_track{};
                    thread_local std::size_t current_track_size = 0;
                    thread_local std::array<char, SPOTIFY_URI_BYTES> notified_track{};
                    thread_local std::size_t notified_track_size = 0;
                    const bool valid_id = !identifier.empty() &&
                        identifier.size() < current_track.size();
                    const bool new_track = valid_id &&
                        (current_track_size != identifier.size() ||
                         std::memcmp(current_track.data(), identifier.data(), identifier.size()) != 0);
                    if (new_track) {
                        /* Do not let queued tail samples from the old track be
                           relabeled after metadata changes. */
                        ring_.flush();
                        std::memcpy(current_track.data(), identifier.data(), identifier.size());
                        current_track[identifier.size()] = '\0';
                        current_track_size = identifier.size();
                    }
                    if (!ring_.push(data, bytes / 4)) return 0;
                    if (!pcm_reported_.exchange(true, std::memory_order_acq_rel))
                        log("Spotify diagnostic: first PCM block reached provider ring");
                    const bool needs_notify = valid_id &&
                        (notified_track_size != identifier.size() ||
                         std::memcmp(notified_track.data(), identifier.data(), identifier.size()) != 0);
                    if (needs_notify && enqueue_track_reached(identifier)) {
                        std::memcpy(notified_track.data(), identifier.data(), identifier.size());
                        notified_track[identifier.size()] = '\0';
                        notified_track_size = identifier.size();
                    }
                    return bytes;
                });
            stage = "register Connect event callback";
            handler->setEventHandler([this](std::unique_ptr<cspot::SpircHandler::Event> event) {
                if (!event) return;
                using Type = cspot::SpircHandler::EventType;
                switch (event->eventType) {
                case Type::PLAY_PAUSE: {
                    /* Also emitted by our game-state pause commands. Remote
                       intent is reported separately below. */
                    break;
                }
                case Type::REMOTE_PLAY_PAUSE: {
                    const bool remote_paused = std::get<bool>(event->data);
                    log(remote_paused ? "Spotify diagnostic: phone paused Connect playback"
                                      : "Spotify diagnostic: phone resumed Connect playback");
                    remote_paused_.store(remote_paused, std::memory_order_release);
                    transport_dirty_.store(true, std::memory_order_release);
                    set_playing(remote_playback_started_.load(std::memory_order_acquire),
                                desired_paused_.load(std::memory_order_acquire) || remote_paused);
                    break;
                }
                case Type::REMOTE_LOAD: {
                    const int remote_count = std::get<int>(event->data);
                    remote_context_active_.store(true, std::memory_order_release);
                    remote_playback_started_.store(false, std::memory_order_release);
                    remote_paused_.store(false, std::memory_order_release);
                    transport_dirty_.store(true, std::memory_order_release);
                    if (remote_count > 0) {
                        char message[112];
                        std::snprintf(message, sizeof(message),
                            "Spotify diagnostic: phone queue accepted (%d tracks)", remote_count);
                        log(message);
                    } else if (remote_count == 0) {
                        log("Spotify diagnostic: phone sent an empty Connect queue");
                        set_status(SPOTIFY_STATUS_ERROR,
                            "Spotify sent an empty phone playback queue");
                    } else {
                        log("Spotify diagnostic: phone queue rejected (invalid track index)");
                        set_status(SPOTIFY_STATUS_ERROR,
                            "Spotify phone queue had an invalid track index");
                    }
                    if (!enqueue(CommandType::remote_load, remote_count))
                        log("Spotify diagnostic: could not queue Connect playback handoff");
                    break;
                }
                case Type::VOLUME:
                    log("Spotify diagnostic: Connect volume event received");
                    break;
                case Type::TRACK_INFO:
                    log("Spotify diagnostic: Connect track-info event received");
                    set_track_event(std::get<cspot::TrackInfo>(event->data));
                    break;
                case Type::DISC:
                    log("Spotify diagnostic: Connect disconnect event received");
                    ring_.invalidate();
                    invalidate_audio();
                    set_connection_failure("Spotify disconnected; reconnecting");
                    break;
                case Type::FLUSH:
                    log("Spotify diagnostic: Connect queue-flush event received");
                    ring_.invalidate();
                    invalidate_audio();
                    break;
                case Type::NEXT:
                    log("Spotify diagnostic: Connect next event received");
                    break;
                case Type::PREV:
                    log("Spotify diagnostic: Connect previous event received");
                    break;
                case Type::SEEK:
                    log("Spotify diagnostic: Connect seek event received");
                    break;
                case Type::PLAYBACK_START:
                    log("Spotify diagnostic: Connect playback-start event received");
                    remote_playback_started_.store(true, std::memory_order_release);
                    remote_paused_.store(false, std::memory_order_release);
                    transport_dirty_.store(true, std::memory_order_release);
                    set_status(SPOTIFY_STATUS_CONNECTING,
                        "Spotify track loaded; waiting for decoded audio");
                    set_playing(true, desired_paused_.load(std::memory_order_acquire));
                    break;
                case Type::DEPLETED:
                    log("Spotify diagnostic: Connect queue-depleted event received");
                    depleted_.store(true, std::memory_order_release);
                    if (remote_context_active_.load(std::memory_order_acquire) &&
                        !remote_playback_started_.load(std::memory_order_acquire))
                        set_status(SPOTIFY_STATUS_ERROR,
                            "Spotify could not load the phone's track; try another track");
                    break;
                default:
                    break;
                }
            });

            stage = "publish attached Connect session";
            handler->setPause(true);
            ctx_ = std::move(context);
            handler_ = std::move(handler);
            active_blob_ = blob;
            pairing_.reset();
            retry_at_ = Clock::time_point{};
            set_status(SPOTIFY_STATUS_READY, "Connected to Spotify");
            log("Spotify diagnostic: Connect session attached; waiting for phone playback");
            set_playing(!context_uri_.empty(), desired_paused_.load(std::memory_order_acquire));
            if (refresh_pending_) {
                refresh_pending_ = false;
                refresh_recent();
            }
            if (!pending_uri_.empty()) {
                const std::string uri = std::move(pending_uri_);
                const bool shuffled = desired_shuffle_.load(std::memory_order_acquire);
                load_context(uri, shuffled, false);
            } else if (!context_uri_.empty() && !context_tracks_.empty()) {
                start_resolved_order(shuffle_);
            }
        } catch (const std::exception &) {
            char message[128];
            std::snprintf(message, sizeof(message),
                          "Spotify diagnostic: session setup threw during %s", stage);
            log(message);
            if (handler) handler->disconnect();
            else if (context) context->session->disconnect();
            reset_session();
            set_connection_failure("Spotify is unreachable; retrying");
            retry_at_ = Clock::now() + std::chrono::seconds(5);
        } catch (...) {
            char message[128];
            std::snprintf(message, sizeof(message),
                          "Spotify diagnostic: session setup failed during %s", stage);
            log(message);
            if (handler) handler->disconnect();
            else if (context) context->session->disconnect();
            reset_session();
            set_connection_failure("Spotify connection failed; retrying");
            retry_at_ = Clock::now() + std::chrono::seconds(5);
        }
    }

    void reset_session() {
        ring_.set_active(false);
        ring_.flush();
        invalidate_audio();
        if (handler_) handler_->disconnect();
        else if (ctx_) ctx_->session->disconnect();
        handler_.reset();
        ctx_.reset();
        transport_blocked_ = true;
        transport_applied_ = false;
        transport_dirty_.store(true, std::memory_order_release);
        set_track("", "");
        set_playing(false, true);
        remote_playback_started_.store(false, std::memory_order_release);
        remote_paused_.store(true, std::memory_order_release);
        system_forced_pause_ = false;
        remote_context_active_.store(remote_context_, std::memory_order_release);
        set_remote_context(remote_context_);
    }

    void begin_pairing() {
        std::string error;
        set_status(SPOTIFY_STATUS_PAIRING, "Pair PS5 in the Spotify app on the same network");
        pairing_ = Pairing::start("GTA6-FM", error);
        if (!pairing_) {
            set_status(SPOTIFY_STATUS_ERROR, error.empty() ? "Spotify pairing could not start" : error);
            retry_at_ = Clock::now() + std::chrono::seconds(8);
        }
    }

    void reauthorize(const std::string &message) {
        if (!context_uri_.empty()) pending_uri_ = context_uri_;
        reset_session();
        unlink(credential_path().c_str());
        active_blob_.reset();
        credentials_available_.store(false, std::memory_order_release);
        pairing_.reset();
        const LinkState next = connection_failure_state(false, true);
        set_status(next == LinkState::Reauthorize ? SPOTIFY_STATUS_REAUTHORIZE
                                                   : SPOTIFY_STATUS_ERROR,
                   message);
        retry_at_ = Clock::now() + std::chrono::seconds(1);
    }

    void retry_connection() {
        spotify_provider_snapshot snapshot{};
        get_snapshot(&snapshot);
        if (snapshot.status == SPOTIFY_STATUS_REAUTHORIZE) {
            retry_at_ = Clock::now();
            return;
        }
        if (snapshot.status == SPOTIFY_STATUS_ERROR) {
            reauthorize("Pair again with a Spotify Premium account");
            return;
        }
        if (!ctx_ && !active_blob_) {
            pairing_.reset();
            retry_at_ = Clock::now();
            return;
        }
        retry_at_ = Clock::now();
    }

    void shuffle_tracks(std::vector<std::string> &out, bool shuffle) {
        out = context_tracks_;
        if (shuffle && out.size() > 1) {
            const auto seed = static_cast<std::uint32_t>(now_ms() ^ (++shuffle_seed_ * 0x9e3779b9u));
            std::minstd_rand random(seed ? seed : 1u);
            std::shuffle(out.begin(), out.end(), random);
        }
    }

    void start_resolved_order(bool shuffle) {
        if (!handler_ || context_uri_.empty() || context_tracks_.empty()) return;
        ring_.set_active(false);
        ring_.flush();
        transport_blocked_ = true;
        remote_context_ = false;
        remote_context_active_.store(false, std::memory_order_release);
        set_remote_context(false);
        transport_applied_ = false;
        played_track_.store(false, std::memory_order_release);
        shuffle_ = shuffle;
        playback_order_.clear();
        shuffle_tracks(playback_order_, shuffle_);
        append_at_ = std::min(kQueueWindow, playback_order_.size());
        const std::size_t first = std::min(kQueueWindow, playback_order_.size());
        std::vector<std::string> window(playback_order_.begin(), playback_order_.begin() + static_cast<std::ptrdiff_t>(first));
        handler_->setPause(true);
        if (!handler_->loadContext(context_uri_, window, 0, shuffle_)) {
            set_status(SPOTIFY_STATUS_ERROR, "Spotify could not start this context");
            return;
        }
        /* loadContext resets TrackPlayer and waits out its data callback. Only
           now may a newly selected source publish PCM to GTA6-FM. */
        ring_.flush();
        transport_blocked_ = false;
        transport_applied_ = false;
        apply_transport_state();
        depleted_.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> guard(state_lock_);
            state_.shuffle = shuffle_ ? 1u : 0u;
        }
        set_status(SPOTIFY_STATUS_READY, "Connected · Spotify Premium playback");
    }

    void apply_transport_state() {
        if (!handler_) {
            ring_.set_active(false);
            transport_applied_ = false;
            return;
        }
        if (remote_context_) {
            const bool source_active = running_.load(std::memory_order_acquire) &&
                desired_active_.load(std::memory_order_acquire);
            const bool audio_available =
                !legacy_audio_unavailable_.load(std::memory_order_acquire);
            const bool should_output = audio_available && connect_output_allowed(
                source_active, desired_paused_.load(std::memory_order_acquire));
            const bool dirty = transport_dirty_.exchange(false, std::memory_order_acq_rel);
            if (!transport_applied_ || dirty || transport_should_play_ != should_output) {
                if (should_output) {
                    ring_.flush();
                    ring_.set_active(true);
                    const bool resume = connect_resume_allowed(
                        true, system_forced_pause_,
                        remote_paused_.load(std::memory_order_acquire));
                    system_forced_pause_ = false;
                    if (resume && remote_playback_started_.load(std::memory_order_acquire))
                        handler_->setPause(false);
                } else {
                    ring_.set_active(false);
                    ring_.flush();
                    const bool system_block = !source_active ||
                        desired_paused_.load(std::memory_order_acquire);
                    if ((system_block || !audio_available) &&
                        remote_playback_started_.load(std::memory_order_acquire) &&
                        !remote_paused_.load(std::memory_order_acquire)) {
                        handler_->setPause(true);
                        system_forced_pause_ = system_block;
                    }
                }
                transport_should_play_ = should_output;
                transport_applied_ = true;
            }
            const bool phone_paused = remote_paused_.load(std::memory_order_acquire);
            set_playing(remote_playback_started_.load(std::memory_order_acquire),
                        !should_output || phone_paused);
            return;
        }
        const bool should_play = !context_uri_.empty() &&
            running_.load(std::memory_order_acquire) &&
            desired_active_.load(std::memory_order_acquire) &&
            !desired_paused_.load(std::memory_order_acquire) && !transport_blocked_ &&
            !legacy_audio_unavailable_.load(std::memory_order_acquire);
        const bool dirty = transport_dirty_.exchange(false, std::memory_order_acq_rel);
        if (!transport_applied_ || dirty || transport_should_play_ != should_play) {
            if (should_play) ring_.flush();
            handler_->setPause(!should_play);
            ring_.set_active(should_play);
            transport_should_play_ = should_play;
            transport_applied_ = true;
        }
        set_playing(!context_uri_.empty(), !should_play);
    }

    void load_context(const std::string &uri, bool shuffle, bool resolve) {
        if (!valid_context_uri(uri)) return;
        if (!ctx_ || !handler_) {
            pending_uri_ = uri;
            desired_shuffle_.store(shuffle, std::memory_order_release);
            return;
        }
        transport_blocked_ = true;
        transport_applied_ = false;
        ring_.set_active(false);
        ring_.flush();
        transport_dirty_.store(true, std::memory_order_release);
        handler_->setPause(true);
        if (resolve || context_uri_ != uri) {
            set_status(SPOTIFY_STATUS_CONNECTING, "Loading Spotify context");
            std::vector<std::string> tracks;
            if (!resolve_context(uri, tracks)) return;
            context_uri_ = uri;
            context_tracks_ = std::move(tracks);
        }
        if (context_tracks_.empty()) {
            set_status(SPOTIFY_STATUS_ERROR, "Spotify context has no playable tracks");
            return;
        }
        start_resolved_order(shuffle);
    }

    void refill_queue() {
        if (!handler_ || playback_order_.empty()) return;
        if (depleted_.exchange(false, std::memory_order_acq_rel)) {
            if (!played_track_.load(std::memory_order_acquire)) {
                set_status(SPOTIFY_STATUS_ERROR,
                    "No playable tracks. Spotify Premium 320 kbps audio is required");
                if (handler_) handler_->setPause(true);
                ring_.invalidate();
                return;
            }
            start_resolved_order(shuffle_); // in-order loops; shuffle gets a fresh permutation.
            return;
        }
        if (append_at_ >= playback_order_.size() ||
            handler_->getTrackQueue()->tracksRemaining() > kAppendThreshold)
            return;
        const std::size_t end = std::min(playback_order_.size(), append_at_ + kQueueWindow);
        std::vector<std::string> window(
            playback_order_.begin() + static_cast<std::ptrdiff_t>(append_at_),
            playback_order_.begin() + static_cast<std::ptrdiff_t>(end));
        handler_->appendToContext(window);
        append_at_ = end;
    }

    void refresh_recent_if_ready() {
        if (refresh_pending_ && ctx_ && handler_) {
            refresh_pending_ = false;
            refresh_recent();
        }
    }

    void process(const Command &command) {
        switch (command.type) {
        case CommandType::menu_open:
        case CommandType::refresh:
            refresh_pending_ = true;
            refresh_recent_if_ready();
            break;
        case CommandType::retry_pairing:
            retry_connection();
            break;
        case CommandType::load_context:
            load_context(command.uri, command.arg != 0, true);
            break;
        case CommandType::favorite:
            set_favorite(command.uri, command.arg != 0);
            break;
        case CommandType::active:
            break;
        case CommandType::pause:
            break;
        case CommandType::next:
            if (handler_) {
                handler_->nextSong();
                ring_.flush();
                transport_applied_ = false;
                apply_transport_state();
            }
            break;
        case CommandType::previous:
            if (handler_) {
                handler_->previousSong();
                ring_.flush();
                transport_applied_ = false;
                apply_transport_state();
            }
            break;
        case CommandType::shuffle:
            if (shuffle_ != (command.arg != 0)) load_context(context_uri_, command.arg != 0, false);
            break;
        case CommandType::track_reached:
            if (handler_) handler_->notifyAudioReachedPlayback(command.uri);
            break;
        case CommandType::remote_load:
            remote_context_ = true;
            remote_context_active_.store(true, std::memory_order_release);
            context_uri_.clear();
            context_tracks_.clear();
            playback_order_.clear();
            append_at_ = 0;
            transport_blocked_ = false;
            transport_applied_ = false;
            system_forced_pause_ = false;
            ring_.flush();
            invalidate_audio();
            set_track("", "");
            set_playing(false, true);
            set_remote_context(true);
            if (command.arg == 0)
                set_status(SPOTIFY_STATUS_ERROR,
                    "Spotify sent an empty phone playback queue");
            else if (command.arg < 0)
                set_status(SPOTIFY_STATUS_ERROR,
                    "Spotify phone queue had an invalid track index");
            else
                set_status(SPOTIFY_STATUS_CONNECTING,
                    "Loading the track selected on your phone");
            transport_dirty_.store(true, std::memory_order_release);
            break;
        }
    }

    void run() noexcept {
        ensure_cspot_logger();
        log("Spotify diagnostic build: session checkpoints enabled; CSpot errors are redacted");
        try {
            run_loop();
        } catch (const std::bad_alloc &) {
            running_.store(false, std::memory_order_release);
            set_failure_status("Spotify provider stopped after an allocation failure");
        } catch (...) {
            running_.store(false, std::memory_order_release);
            set_failure_status("Spotify provider stopped after an internal error");
        }
        running_.store(false, std::memory_order_release);
        try { reset_session(); } catch (...) {}
        pairing_.reset();
    }

    void run_loop() {
        g_login5_invalid_credentials.store(false, std::memory_order_release);
        if (!ensure_storage()) {
            set_status(SPOTIFY_STATUS_ERROR, "Private Spotify storage could not be secured");
            return;
        }
        set_remote_context(remote_context_);
        load_favorites();
        active_blob_ = read_saved_login();
        credentials_available_.store(active_blob_ != nullptr, std::memory_order_release);
        if (active_blob_) {
            set_status(SPOTIFY_STATUS_CONNECTING, "Connecting to saved Spotify account");
            attach_session(active_blob_);
        } else {
            begin_pairing();
        }

        while (running_.load(std::memory_order_acquire)) {
            if (g_login5_invalid_credentials.exchange(false, std::memory_order_acq_rel)) {
                log("Spotify login5 rejected the saved pairing; clearing it and requesting a fresh pair");
                reauthorize("Spotify pairing is outdated; pair this PS5 again");
            }
            Command command{};
            while (commands_.pop(command)) {
                if (command.generation == generation_.load(std::memory_order_acquire))
                    process(command);
            }
            if (g_audio_key_denied.exchange(false, std::memory_order_acq_rel)) {
                legacy_audio_unavailable_.store(true, std::memory_order_release);
                ring_.set_active(false);
                ring_.flush();
                if (handler_) handler_->setPause(true);
                set_status(SPOTIFY_STATUS_ERROR,
                    "Spotify denied this Connect client's audio key; use the official player");
                set_playing(false, true);
                log("Spotify diagnostic: Connect accepted but the legacy audio-key request was denied");
            }
            apply_transport_state();

            if (pairing_) {
                std::string error;
                auto login = pairing_->take_login(error);
                if (!error.empty()) set_status(SPOTIFY_STATUS_ERROR, error);
                if (login) {
                    active_blob_ = login;
                    credentials_available_.store(true, std::memory_order_release);
                    attach_session(login);
                } else if (pairing_ && pairing_->lost()) {
                    pairing_.reset();
                    retry_at_ = Clock::now() + std::chrono::seconds(2);
                    set_status(SPOTIFY_STATUS_DISCONNECTED, "Pairing ended; restart pairing from Spotify");
                }
            }

            if (ctx_ && handler_) {
                const auto track_player = handler_->getTrackPlayer();
                const auto track_queue = handler_->getTrackQueue();
                if (ctx_->session->taskFailed() ||
                    (track_player && track_player->taskFailed()) ||
                    (track_queue && track_queue->taskFailed())) {
                    set_connection_failure("Spotify playback worker stopped; reconnecting");
                    reset_session();
                    retry_at_ = Clock::now() + std::chrono::seconds(5);
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    continue;
                }
                try {
                    ctx_->session->handlePacket();
                    if (!ctx_->session->isConnected()) {
                        set_connection_failure("Spotify disconnected; reconnecting");
                        if (retry_at_ == Clock::time_point{})
                            retry_at_ = Clock::now() + std::chrono::seconds(5);
                        if (Clock::now() >= retry_at_) {
                            auto retry_blob = active_blob_;
                            reset_session();
                            retry_at_ = Clock::time_point{};
                            attach_session(retry_blob);
                        }
                    } else {
                        refill_queue();
                        refresh_recent_if_ready();
                    }
                } catch (...) {
                    set_connection_failure("Spotify connection lost; reconnecting");
                    reset_session();
                    retry_at_ = Clock::now() + std::chrono::seconds(5);
                }
            } else if (Clock::now() >= retry_at_) {
                if (active_blob_) attach_session(active_blob_);
                else if (!pairing_) begin_pairing();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    std::string data_dir_;
    std::atomic<spotify_provider_log_fn> logger_{nullptr};
    std::atomic<bool> running_{false};
    std::atomic<std::uint32_t> generation_{0};
    std::atomic<bool> desired_paused_{true};
    std::atomic<bool> desired_active_{false};
    std::atomic<bool> desired_shuffle_{false};
    std::atomic<bool> credentials_available_{false};
    std::atomic<bool> depleted_{false};
    std::atomic<bool> played_track_{false};
    std::atomic<bool> remote_playback_started_{false};
    std::atomic<bool> remote_paused_{true};
    std::atomic<bool> remote_context_active_{true};
    std::atomic<bool> pcm_reported_{false};
    std::atomic<bool> legacy_audio_unavailable_{false};
    CommandRing commands_;
    PcmBlockRing ring_;
    std::thread worker_;
    std::mutex lifecycle_lock_;
    std::mutex state_lock_;
    spotify_provider_snapshot state_{};
    std::unique_ptr<Pairing> pairing_;
    std::shared_ptr<cspot::LoginBlob> active_blob_;
    std::shared_ptr<cspot::Context> ctx_;
    std::shared_ptr<cspot::SpircHandler> handler_;
    std::vector<RecentItem> recent_;
    std::vector<RecentItem> favorites_;
    std::string pending_uri_;
    std::string context_uri_;
    std::vector<std::string> context_tracks_;
    std::vector<std::string> playback_order_;
    std::size_t append_at_ = 0;
    std::uint32_t shuffle_seed_ = 0;
    bool shuffle_ = false;
    bool refresh_pending_ = false;
    bool transport_blocked_ = true;
    bool transport_applied_ = false;
    bool transport_should_play_ = false;
    bool remote_context_ = true;
    bool system_forced_pause_ = false;
    std::atomic<bool> transport_dirty_{true};
    Clock::time_point retry_at_{};
};

Provider g_provider;

} // namespace

void provider_log(const char *message) {
    if (message) g_provider.external_log(message);
}

} // namespace gta6fm::spotify

extern "C" {
int spotify_provider_start(const char *data_dir, spotify_provider_log_fn logger) {
    try {
        return gta6fm::spotify::g_provider.start(data_dir, logger);
    } catch (...) {
        return -1;
    }
}
void spotify_provider_shutdown(void) {
    try { gta6fm::spotify::g_provider.shutdown(); } catch (...) {}
}
void spotify_provider_menu_open(void) { gta6fm::spotify::g_provider.enqueue(gta6fm::spotify::CommandType::menu_open); }
void spotify_provider_refresh(void) { gta6fm::spotify::g_provider.enqueue(gta6fm::spotify::CommandType::refresh); }
void spotify_provider_retry_pairing(void) { gta6fm::spotify::g_provider.enqueue(gta6fm::spotify::CommandType::retry_pairing); }
int spotify_provider_select_context(const char *uri, int shuffle) {
    if (!uri || (std::strncmp(uri, "spotify:album:", 14) != 0 &&
                 std::strncmp(uri, "spotify:playlist:", 17) != 0)) return -1;
    return gta6fm::spotify::g_provider.select(uri, shuffle != 0) ? 0 : -1;
}
int spotify_provider_favorite(const char *uri, int favorite) {
    if (!uri) return -1;
    return gta6fm::spotify::g_provider.enqueue(gta6fm::spotify::CommandType::favorite, favorite, uri) ? 0 : -1;
}
void spotify_provider_set_active(int active) { gta6fm::spotify::g_provider.set_active(active != 0); }
void spotify_provider_set_paused(int paused) { gta6fm::spotify::g_provider.set_paused(paused != 0); }
void spotify_provider_next(void) { gta6fm::spotify::g_provider.next(); }
void spotify_provider_previous(void) { gta6fm::spotify::g_provider.previous(); }
void spotify_provider_set_shuffle(int shuffle) { gta6fm::spotify::g_provider.set_shuffle(shuffle != 0); }
size_t spotify_provider_read_pcm(int16_t *stereo, size_t max_frames) {
    return gta6fm::spotify::g_provider.read_pcm(stereo, max_frames);
}
void spotify_provider_get_snapshot(spotify_provider_snapshot *snapshot) {
    gta6fm::spotify::g_provider.get_snapshot(snapshot);
}
}
