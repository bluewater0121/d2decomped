// SPDX-License-Identifier: GPL-3.0-or-later
// Definitions for tile_pick.hpp.
#include "tile_pick.hpp"

#include <rules.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace d2d::drlg {

std::vector<const Dt1File*> room_dt1_list(std::uint32_t mask, const RoomDt1s& dt1s) {
    std::vector<const Dt1File*> list;
    for (int bit = 0; bit < 32; ++bit)
        if ((mask >> bit & 1) && dt1s.by_bit[std::size_t(bit)]) list.push_back(dt1s.by_bit[std::size_t(bit)]);
    for (const auto* file : dt1s.always) if (file) list.push_back(file);
    return list;
}

// FUN_0066d820's hash buckets, built once a file instead of a scan of it
// for every pick (a level is laid again each time rooms come up).
void index_dt1_keys(Dt1File& file) {
    file.by_key.clear();
    for (int index = int(file.tiles.size()) - 1; index >= 0; --index) {
        const auto& tile = file.tiles[std::size_t(index)];
        file.by_key[Dt1Key{ tile.orient, tile.style, tile.seq }].push_back(index);
    }
}

void find_candidates(TileCandidates& out, const std::vector<const Dt1File*>& list, int orient, int style, int seq) {
    out.count = 0;
    for (const auto* file : list) {
        const auto bucket = file->by_key.find(Dt1Key{ orient, style, seq });
        if (bucket == file->by_key.end()) continue;
        for (const int index : bucket->second) {
            if (out.count >= 40) return;
            out.at[out.count++] = { file, index };
        }
    }
}

std::vector<std::pair<const Dt1File*, int>> tile_candidates(const std::vector<const Dt1File*>& list, int orient, int style, int seq) {
    TileCandidates found;
    find_candidates(found, list, orient, style, seq);
    return { found.at.begin(), found.at.begin() + std::ptrdiff_t(found.count) };
}

std::pair<const Dt1File*, int> pick_tile(const std::vector<const Dt1File*>& list, d2d::rules::Rng& rng, int orient,
                                           std::uint32_t word) {
    const int style = word ? int((word >> 20) & 0x3f) : 0, seq = word ? int((word >> 8) & 0xff) : 0;
    TileCandidates candidates;
    find_candidates(candidates, list, orient, style, seq);
    if (candidates.empty()) {
        find_candidates(candidates, list, 10, 0, 0);
        return candidates.empty() ? std::pair<const Dt1File*, int>{ nullptr, -1 } : candidates.at[0];
    }
    int total = 0;
    for (std::size_t i = 0; i < candidates.count; ++i) total += candidates.at[i].first->tiles[std::size_t(candidates.at[i].second)].rarity;
    if (total < 1) return candidates.at[0];
    int roll = int(rng(total)) + 1;
    std::size_t index = 0;
    while (candidates.count > 1 && roll > 0) { roll -= candidates.at[index].first->tiles[std::size_t(candidates.at[index].second)].rarity; ++index; }
    return candidates.at[index ? index - 1 : 0];
}

}  // namespace d2d::drlg
