// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: Raibatsu (hello@raibatsu.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/ingame_overlay.h"

#include <atomic>
#include <mutex>

namespace Common::IngameOverlay {

namespace {

std::mutex s_mutex;
State s_state;
std::atomic<bool> s_open{false};
std::atomic<float> s_hold_progress{0.0f};
std::atomic<bool> s_redraw_requested{false};

} // namespace

void SetState(State state) {
    const bool open = state.open;
    const bool was_open = s_open.exchange(open, std::memory_order_relaxed);
    {
        std::scoped_lock lock{s_mutex};
        s_state = std::move(state);
    }
    if (was_open != open) {
        s_redraw_requested.store(true, std::memory_order_release);
    }
}

State GetState() {
    std::scoped_lock lock{s_mutex};
    return s_state;
}

bool IsOpen() {
    return s_open.load(std::memory_order_relaxed);
}

void SetHoldProgress(float progress) {
    if (s_hold_progress.exchange(progress, std::memory_order_relaxed) != progress) {
        s_redraw_requested.store(true, std::memory_order_release);
    }
}

float GetHoldProgress() {
    return s_hold_progress.load(std::memory_order_relaxed);
}

bool ConsumeRedrawRequest() {
    return s_redraw_requested.exchange(false, std::memory_order_acquire);
}

} // namespace Common::IngameOverlay
