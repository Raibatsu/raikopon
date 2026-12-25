// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: Raibatsu (hello@raibatsu.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "citra_switch/ui_game_icons.h"

#include <cstring>
#include <unordered_map>

#include "citra_switch/gametdb.h"

namespace SwitchFrontend {

namespace {

std::vector<AtlasRegion> s_game_icon_regions;
// Keyed by "<product_code>_<cfg_language>" - different languages can have different cached
// covers for the same title, so the language is part of the cache key. Cleared in
// LoadGameIcons() alongside s_game_icon_regions, since both live in the same GpuCanvas atlas and
// that atlas is rebuilt fresh every RunLauncher() session - a region cached against a previous
// atlas is meaningless once that atlas is gone.
std::unordered_map<std::string, CoverArt> s_cover_regions;
std::unordered_map<std::string, std::uint32_t> s_cover_misses;

constexpr std::uint32_t kMaxCoverEdge = 400;
constexpr std::uint32_t kCoverSlotEdge = kMaxCoverEdge + 2;
constexpr std::size_t kCoverSlotCount = 4;

struct CoverSlot {
    AtlasRegion region{};
    std::string key;
};
std::vector<CoverSlot> s_cover_slots;
std::size_t s_next_cover_slot = 0;
std::unordered_map<std::uint32_t, std::vector<AtlasRegion>> s_icon_pool;

void ReserveCoverSlots(GpuCanvas& canvas, GlyphAtlas& atlas) {
    while (s_cover_slots.size() < kCoverSlotCount) {
        const AtlasRegion region = atlas.ReserveAtlasRegion(canvas, kCoverSlotEdge, kCoverSlotEdge);
        if (region.u1 <= region.u0) {
            return;
        }
        s_cover_slots.push_back(CoverSlot{region, {}});
    }
}

CoverSlot* AcquireCoverSlot(GpuCanvas& canvas, GlyphAtlas& atlas) {
    ReserveCoverSlots(canvas, atlas);
    if (s_cover_slots.empty()) {
        return nullptr;
    }
    CoverSlot& slot = s_cover_slots[s_next_cover_slot++ % s_cover_slots.size()];
    s_cover_regions.erase(slot.key);
    slot.key.clear();
    return &slot;
}

} // namespace

void ResetCoverCache() {
    s_cover_regions.clear();
    s_cover_misses.clear();
    s_cover_slots.clear();
    s_next_cover_slot = 0;
    s_icon_pool.clear();
}

void LoadGameIcons(GpuCanvas& canvas, GlyphAtlas& atlas, const std::vector<GameEntry>& games) {
    s_cover_regions.clear();
    s_cover_misses.clear();
    for (CoverSlot& slot : s_cover_slots) {
        slot.key.clear();
    }
    ReserveCoverSlots(canvas, atlas);
    s_game_icon_regions.assign(games.size(), AtlasRegion{});
    std::unordered_map<std::uint32_t, std::size_t> used_icons;
    for (std::size_t i = 0; i < games.size(); ++i) {
        const GameEntry& entry = games[i];
        if (entry.icon_size <= 0 ||
            entry.icon.size() != static_cast<std::size_t>(entry.icon_size * entry.icon_size)) {
            continue;
        }
        const auto size = static_cast<std::uint32_t>(entry.icon_size);
        std::vector<AtlasRegion>& pool = s_icon_pool[size];
        std::size_t& used = used_icons[size];
        if (used == pool.size()) {
            const AtlasRegion reserved = atlas.ReserveAtlasRegion(canvas, size, size);
            if (reserved.u1 <= reserved.u0) {
                continue;
            }
            pool.push_back(reserved);
        }
        const AtlasRegion region = pool[used++];
        canvas.UpdateAtlasRegion(region.x, region.y, size, size,
                                 reinterpret_cast<const std::uint8_t*>(entry.icon.data()));
        s_game_icon_regions[i] = region;
    }
}

AtlasRegion GetGameIconRegion(std::size_t index) {
    if (index >= s_game_icon_regions.size()) {
        return {};
    }
    return s_game_icon_regions[index];
}

std::optional<CoverArt> GetCoverRegion(GpuCanvas& canvas, GlyphAtlas& atlas,
                                       const GameEntry& entry, int cfg_language) {
    if (entry.product_code.empty() || !GetGameTdbEnabled()) {
        return std::nullopt;
    }

    const std::string key = entry.product_code + "_" + std::to_string(cfg_language);
    const auto cached = s_cover_regions.find(key);
    if (cached != s_cover_regions.end()) {
        return cached->second;
    }

    const std::uint32_t generation = CoverCacheGeneration();
    const auto missed = s_cover_misses.find(key);
    if (missed != s_cover_misses.end() && missed->second == generation) {
        RequestCover(entry.product_code, cfg_language);
        return std::nullopt;
    }
    s_cover_misses[key] = generation;

    const std::optional<CoverImage> image = GetCachedCover(entry.product_code, cfg_language);
    if (!image) {
        return std::nullopt;
    }
    const auto w = static_cast<std::uint32_t>(image->width);
    const auto h = static_cast<std::uint32_t>(image->height);
    CoverSlot* const slot =
        w > kMaxCoverEdge || h > kMaxCoverEdge ? nullptr : AcquireCoverSlot(canvas, atlas);
    if (slot == nullptr) {
        return std::nullopt;
    }

    const std::uint32_t padded_w = w + 2;
    const std::uint32_t padded_h = h + 2;
    std::vector<std::uint32_t> padded(static_cast<std::size_t>(padded_w) * padded_h, 0);
    for (std::uint32_t row = 0; row < h; ++row) {
        std::memcpy(padded.data() + static_cast<std::size_t>(row + 1) * padded_w + 1,
                    reinterpret_cast<const std::uint8_t*>(image->pixels.data()) +
                        static_cast<std::size_t>(row) * w * 4,
                    static_cast<std::size_t>(w) * 4);
    }
    if (!canvas.UpdateAtlasRegion(slot->region.x, slot->region.y, padded_w, padded_h,
                                  reinterpret_cast<const std::uint8_t*>(padded.data()))) {
        return std::nullopt;
    }
    slot->key = key;

    const float atlas_w = static_cast<float>(canvas.AtlasWidth());
    const float atlas_h = static_cast<float>(canvas.AtlasHeight());
    const AtlasRegion region{
        .x = slot->region.x + 1,
        .y = slot->region.y + 1,
        .u0 = static_cast<float>(slot->region.x + 1) / atlas_w,
        .v0 = static_cast<float>(slot->region.y + 1) / atlas_h,
        .u1 = static_cast<float>(slot->region.x + 1 + w) / atlas_w,
        .v1 = static_cast<float>(slot->region.y + 1 + h) / atlas_h,
    };
    const CoverArt art{region, image->width, image->height};
    s_cover_regions[key] = art;
    return art;
}

} // namespace SwitchFrontend
