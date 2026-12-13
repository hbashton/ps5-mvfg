/* PS5 phone pairing support, adapted from the Spot5 pairing behavior. */
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>

namespace cspot { class LoginBlob; }

namespace gta6fm::spotify {

class Pairing {
public:
    static std::unique_ptr<Pairing> start(const char *device_name, std::string &error);
    ~Pairing();
    Pairing(const Pairing &) = delete;
    Pairing &operator=(const Pairing &) = delete;

    std::shared_ptr<cspot::LoginBlob> take_login(std::string &error);
    bool lost() const { return lost_; }

private:
    Pairing() = default;
    std::optional<std::map<std::string, std::string>> next_query();
    std::shared_ptr<cspot::LoginBlob> blob_;
    std::string info_json_;
    int control_ = -1;
    std::string inbox_;
    bool lost_ = false;
};

void provider_log(const char *message);

} // namespace gta6fm::spotify
