/* PS5 phone pairing support, adapted from Spot5. */
// SPDX-License-Identifier: GPL-3.0-or-later
#include "spotify_pairing.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <exception>

#include "LoginBlob.h"
#include "civetweb.h"

extern "C" {
extern const unsigned char gta6fm_mdns_helper_start[];
extern const unsigned char gta6fm_mdns_helper_end[];
}

namespace gta6fm::spotify {
namespace {

constexpr int kElfLoaderPort = 9021;
constexpr int kControlPort = 7865;
constexpr std::size_t kMaxBody = 32 * 1024;

bool send_helper(std::string &error) {
    const std::size_t bytes = static_cast<std::size_t>(gta6fm_mdns_helper_end - gta6fm_mdns_helper_start);
    if (!bytes || bytes > 8u * 1024u * 1024u) {
        error = "The Spotify pairing helper is missing or invalid";
        return false;
    }
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in loader{};
    loader.sin_len = sizeof(loader);
    loader.sin_family = AF_INET;
    loader.sin_port = htons(kElfLoaderPort);
    loader.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || connect(fd, reinterpret_cast<sockaddr *>(&loader), sizeof(loader)) != 0) {
        if (fd >= 0) close(fd);
        error = "Spotify pairing needs the PS5 ELF loader on port 9021";
        return false;
    }
    std::size_t sent = 0;
    while (sent < bytes) {
        const ssize_t count = send(fd, gta6fm_mdns_helper_start + sent, bytes - sent, 0);
        if (count <= 0) break;
        sent += static_cast<std::size_t>(count);
    }
    close(fd); // EOF tells elfldr to start the helper.
    if (sent != bytes) {
        error = "Could not start the Spotify pairing helper";
        return false;
    }
    return true;
}

int connect_control() {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in helper{};
    helper.sin_len = sizeof(helper);
    helper.sin_family = AF_INET;
    helper.sin_port = htons(kControlPort);
    helper.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd >= 0 && connect(fd, reinterpret_cast<sockaddr *>(&helper), sizeof(helper)) == 0)
        return fd;
    if (fd >= 0) close(fd);
    return -1;
}

int open_control() {
    for (int attempt = 0; attempt < 30; ++attempt) {
        const int fd = connect_control();
        if (fd >= 0) {
            timeval timeout{1, 0};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            char ready[6];
            if (recv(fd, ready, sizeof(ready), MSG_WAITALL) == 6 &&
                std::memcmp(ready, "READY\n", 6) == 0)
                return fd;
            close(fd);
        }
        usleep(200000);
    }
    return -1;
}

} // namespace

std::unique_ptr<Pairing> Pairing::start(const char *device_name, std::string &error) {
    std::unique_ptr<Pairing> pairing(new Pairing());
    try {
        pairing->blob_ = std::make_shared<cspot::LoginBlob>(device_name ? device_name : "GTA6-FM");
        pairing->info_json_ = pairing->blob_->buildZeroconfInfo();
    } catch (const std::exception &) {
        error = "Spotify pairing could not initialize";
        return nullptr;
    }
    if (!send_helper(error)) return nullptr;
    pairing->control_ = open_control();
    const std::string hello = "INFO " + std::to_string(pairing->info_json_.size()) + "\n" + pairing->info_json_;
    std::size_t sent = 0;
    while (pairing->control_ >= 0 && sent < hello.size()) {
        const ssize_t count = send(pairing->control_, hello.data() + sent, hello.size() - sent, 0);
        if (count <= 0) break;
        sent += static_cast<std::size_t>(count);
    }
    if (pairing->control_ < 0 || sent != hello.size()) {
        error = "The Spotify pairing helper did not answer";
        return nullptr;
    }
    const int flags = fcntl(pairing->control_, F_GETFL, 0);
    if (flags >= 0) fcntl(pairing->control_, F_SETFL, flags | O_NONBLOCK);
    provider_log("Spotify pairing is available in the phone app on the same network");
    return pairing;
}

Pairing::~Pairing() {
    if (control_ < 0) return;
    close(control_);
    for (int attempt = 0; attempt < 15; ++attempt) {
        const int fd = connect_control();
        if (fd < 0) break;
        close(fd);
        usleep(200000);
    }
}

std::optional<std::map<std::string, std::string>> Pairing::next_query() {
    char chunk[4096];
    for (;;) {
        const ssize_t got = recv(control_, chunk, sizeof(chunk), 0);
        if (got > 0) {
            if (inbox_.size() + static_cast<std::size_t>(got) > kMaxBody + 128) {
                lost_ = true;
                return std::nullopt;
            }
            inbox_.append(chunk, static_cast<std::size_t>(got));
        } else {
            if (got == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) lost_ = true;
            break;
        }
    }
    const std::size_t line = inbox_.find('\n');
    if (line == std::string::npos || line > 32 || inbox_.compare(0, 6, "LOGIN ") != 0)
        return std::nullopt;
    char *end = nullptr;
    const unsigned long length = std::strtoul(inbox_.c_str() + 6, &end, 10);
    if (!end || *end != '\n' || length == 0 || length > kMaxBody) {
        lost_ = true;
        return std::nullopt;
    }
    if (inbox_.size() < line + 1 + length) return std::nullopt;
    const std::string form = inbox_.substr(line + 1, length);
    inbox_.erase(0, line + 1 + length);
    mg_header fields[10]{};
    const int count = mg_split_form_urlencoded(form.data(), fields, 10);
    if (count < 0 || count > 10) {
        lost_ = true;
        return std::nullopt;
    }
    std::map<std::string, std::string> query;
    for (int i = 0; i < count; ++i)
        if (fields[i].name && fields[i].name[0])
            query[fields[i].name] = fields[i].value ? fields[i].value : "";
    provider_log("Spotify login received from paired phone");
    return query;
}

std::shared_ptr<cspot::LoginBlob> Pairing::take_login(std::string &error) {
    if (control_ < 0 || lost_) return nullptr;
    auto query = next_query();
    if (!query) return nullptr;
    const auto blob = query->find("blob");
    const auto client_key = query->find("clientKey");
    const auto username = query->find("userName");
    if (blob == query->end() || blob->second.size() < 64 ||
        client_key == query->end() || client_key->second.empty() ||
        username == query->end() || username->second.empty()) {
        error = "The phone's Spotify login was incomplete";
        return nullptr;
    }
    try {
        blob_->loadZeroconfQuery(*query);
    } catch (const std::exception &) {
        error = "The phone's Spotify login could not be read";
        return nullptr;
    }
    if (blob_->username.empty()) {
        error = "The phone's Spotify login could not be read";
        return nullptr;
    }
    return blob_;
}

} // namespace gta6fm::spotify
