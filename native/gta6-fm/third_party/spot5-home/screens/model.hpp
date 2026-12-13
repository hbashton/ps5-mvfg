// spot5 - Home parser data structures, trimmed to the metadata parser contract.
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace screens {

struct Card {
    std::string uri;
    std::string title;
    std::string subtitle;
    std::string description;
    std::string image;
    std::string image_large;
    std::string wide;
    bool round = false;
};

struct TrackRow {
    std::string uri;
    std::string title;
    std::string artists;
    std::string album;
    std::uint32_t duration_ms = 0;
    std::string image;
    std::string album_uri;
    std::vector<Card> artist_cards;
};

struct Shelf {
    std::string title;
    bool shortcuts = false;
    std::vector<Card> cards;
};

struct HomePage {
    std::vector<Shelf> shelves;
};

} // namespace screens
