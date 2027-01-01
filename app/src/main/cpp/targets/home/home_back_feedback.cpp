/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "home_back_feedback.h"
#include "home_back_arrow.h"
#include "home_back_hold.h"
#include "home_back_local_backend.h"
#include "home_native_context.h"
#include <android/log.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace {
std::mutex lock;
std::condition_variable changed;
std::atomic_bool started{false};
std::atomic<uint64_t> active_session{0}, presented_session{0};
std::atomic_bool icon_ready{false};
std::atomic<uint64_t> available_session{0};
std::atomic<float> native_short_side{0};
std::atomic<float> native_screen_width{0};
home_back_feedback::HoldState hold;

std::mutex icon_lock;
std::shared_ptr<const BackIconPreview> icon;

uint64_t pending_preload_session = 0;
bool pending_preload_left = false;
int32_t target_task_id = -1;
uint64_t target_task_session = 0;
int32_t committed_task_id = -1;
bool pending_switch = false;
int32_t switch_task_id = -1;
bool pending_haptic = false;

uint64_t uptime() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

void trigger_haptic() {
    void *rt = hc_native_context_get_retained();
    if (!rt) {
        hc_native_context_refresh();
        rt = hc_native_context_get_retained();
    }
    if (!hc_back_local_haptic(rt)) {
        __android_log_print(ANDROID_LOG_WARN, "HyperCeiler.BackArrow",
                            "local haptic skipped runtime=%p", rt);
    }
}

void run() {
    std::vector<uint8_t> rgba(HC_BACK_ICON_BYTES);
    for (;;) {
        bool refresh = false;
        bool do_haptic = false;
        bool do_switch = false;
        int32_t sw_tid = -1;
        uint64_t preload_session = 0;
        bool preload_left = false;

        {
            std::unique_lock guard(lock);
            uint64_t now = uptime();
            hold.advance(now);
            if (hold.active && now > hold.start && now - hold.start > 10000) {
                hold.reset();
                active_session.store(0, std::memory_order_release);
                pending_preload_session = 0;
            }

            bool was_ready = icon_ready.load(std::memory_order_acquire);
            bool ready = hold.active &&
                         available_session.load(std::memory_order_acquire) == hold.start &&
                         hold.evaluate(now);
            if (ready && !was_ready) {
                icon_ready.store(true, std::memory_order_release);
                refresh = true;
                if (presented_session.load(std::memory_order_acquire) != hold.start) {
                    presented_session.store(hold.start, std::memory_order_release);
                    do_haptic = true;
                }
                __android_log_print(ANDROID_LOG_INFO, "HyperCeiler.BackArrow",
                                    "native hold ready session=%llu fullMs=%llu limitPx=%.1f",
                                    static_cast<unsigned long long>(hold.start),
                                    static_cast<unsigned long long>(
                                        now >= hold.full_since ? now - hold.full_since : 0),
                                    hold.limit);
            } else if (!ready && was_ready) {
                icon_ready.store(false, std::memory_order_release);
                presented_session.store(0, std::memory_order_release);
                refresh = hold.active;
            }

            if (pending_haptic) {
                do_haptic = true;
                pending_haptic = false;
            }
            if (pending_switch) {
                do_switch = true;
                sw_tid = switch_task_id;
                pending_switch = false;
                switch_task_id = -1;
            } else if (pending_preload_session != 0) {
                preload_session = pending_preload_session;
                preload_left = pending_preload_left;
                pending_preload_session = 0;
            }

            if (!refresh && !do_haptic && !do_switch && preload_session == 0) {
                if (!hold.active) {
                    changed.wait(guard, [] {
                        return pending_switch || pending_preload_session != 0 ||
                               pending_haptic || hold.active;
                    });
                } else {
                    uint64_t wake = hold.start + 10001;
                    if (!ready || !hold.speed_ok())
                        wake = std::min(wake, hold.deadline());
                    changed.wait_for(guard, std::chrono::milliseconds(wake > now ? wake - now : 1));
                }
                continue;
            }
        }

        if (do_haptic)
            trigger_haptic();
        if (refresh)
            hc_back_arrow_refresh();
        if (do_switch)
            (void)hc_back_local_switch(sw_tid);

        if (preload_session != 0) {
            int32_t tid = -1;
            bool has_icon = false;
            bool ok = hc_back_local_preload(&tid, rgba.data(), &has_icon);
            if (ok && tid > 0 && has_icon) {
                auto next = std::make_shared<BackIconPreview>();
                next->session = preload_session;
                next->left = preload_left;
                next->width = HC_BACK_ICON_SIZE;
                next->height = HC_BACK_ICON_SIZE;
                next->pixels.resize(HC_BACK_ICON_BYTES);
                std::memcpy(next->pixels.data(), rgba.data(), HC_BACK_ICON_BYTES);
                {
                    std::lock_guard image_guard(icon_lock);
                    icon = std::move(next);
                }
                std::lock_guard guard(lock);
                if (hold.active && hold.start == preload_session) {
                    target_task_id = tid;
                    target_task_session = preload_session;
                    available_session.store(preload_session, std::memory_order_release);
                }
            }
        }
    }
}
} // namespace

void hc_back_feedback_start() {
    bool expected = false;
    if (started.compare_exchange_strong(expected, true))
        std::thread(run).detach();
}

void hc_back_feedback_short_side(float pixels) {
    if (!std::isfinite(pixels) || pixels <= 0 || pixels > 32768)
        return;
    if (native_short_side.exchange(pixels, std::memory_order_acq_rel) != pixels)
        __android_log_print(ANDROID_LOG_INFO, "HyperCeiler.BackArrow",
                            "native screen shortSidePx=%.1f", pixels);
}

void hc_back_feedback_screen_width(float pixels) {
    if (!std::isfinite(pixels) || pixels <= 0 || pixels > 32768)
        return;
    if (native_screen_width.exchange(pixels, std::memory_order_acq_rel) != pixels)
        __android_log_print(ANDROID_LOG_INFO, "HyperCeiler.BackArrow",
                            "native screen widthPx=%.1f", pixels);
}

bool hc_back_feedback_touch(uintptr_t owner, int action, int pointers, float x, float y, int64_t time,
                            float density, float width, uint64_t revision) {
    if (!started.load(std::memory_order_acquire))
        return false;
    float live_w = native_screen_width.load(std::memory_order_acquire);
    float effective_width = live_w > 0.f ? live_w : width;
    float short_side = native_short_side.load(std::memory_order_acquire);
    if (short_side <= 0.f || short_side > effective_width)
        short_side = effective_width;
    bool shown = false, valid = false, refresh = false;
    {
        std::lock_guard guard(lock);
        valid = hold.update(owner, action, pointers, x, y, time, density, effective_width, revision,
                            short_side);
        if (!valid) {
            active_session.store(0, std::memory_order_release);
            icon_ready.store(false, std::memory_order_release);
            available_session.store(0, std::memory_order_release);
            presented_session.store(0, std::memory_order_release);
            pending_preload_session = 0;
            target_task_id = -1;
            target_task_session = 0;
        } else if (action == 0) {
            icon_ready.store(false, std::memory_order_release);
            available_session.store(0, std::memory_order_release);
            presented_session.store(0, std::memory_order_release);
            active_session.store(hold.start, std::memory_order_release);
            target_task_id = -1;
            target_task_session = 0;
            pending_preload_session = hold.start;
            pending_preload_left = hold.left();
        } else if (action == 1) {
            shown = icon_ready.load(std::memory_order_acquire) &&
                    presented_session.load(std::memory_order_acquire) == hold.start &&
                    hold.can_commit();
            if (shown) {
                committed_task_id = (target_task_session == hold.start) ? target_task_id : -1;
            }
            hold.reset();
            active_session.store(0, std::memory_order_release);
            icon_ready.store(false, std::memory_order_release);
            pending_preload_session = 0;
        } else if (icon_ready.load(std::memory_order_acquire) && !hold.evaluate(uint64_t(time))) {
            icon_ready.store(false, std::memory_order_release);
            presented_session.store(0, std::memory_order_release);
            refresh = true;
            __android_log_print(ANDROID_LOG_INFO, "HyperCeiler.BackArrow",
                                "native hold cancelled session=%llu inwardPx=%.1f limitPx=%.1f",
                                static_cast<unsigned long long>(hold.start), hold.inward(),
                                hold.limit);
        }
        changed.notify_one();
    }
    if (refresh)
        hc_back_arrow_refresh();
    return action == 1 && valid && shown;
}

void hc_back_feedback_cancel() {
    std::lock_guard guard(lock);
    hold.reset();
    active_session.store(0, std::memory_order_release);
    icon_ready.store(false, std::memory_order_release);
    available_session.store(0, std::memory_order_release);
    presented_session.store(0, std::memory_order_release);
    pending_preload_session = 0;
    target_task_id = -1;
    target_task_session = 0;
    committed_task_id = -1;
}

BackVisualState hc_back_feedback_visual(bool left) {
    std::lock_guard guard(lock);
    if (!hold.active || hold.left() != left)
        return {};
    BackVisualState state{hold.start, icon_ready.load(std::memory_order_acquire), {}};
    std::lock_guard image_guard(icon_lock);
    if (icon && icon->session == hold.start && icon->left == left)
        state.icon = icon;
    return state;
}

bool hc_back_feedback_presented(uint64_t session) {
    std::lock_guard guard(lock);
    if (!icon_ready.load(std::memory_order_acquire) || !session ||
        session != active_session.load(std::memory_order_acquire))
        return false;
    if (presented_session.load(std::memory_order_acquire) == session)
        return false;
    presented_session.store(session, std::memory_order_release);
    pending_haptic = true;
    changed.notify_one();
    return true;
}

void hc_back_feedback_commit() {
    if (!started.load(std::memory_order_acquire))
        return;
    std::lock_guard guard(lock);
    switch_task_id = committed_task_id;
    committed_task_id = -1;
    pending_switch = true;
    changed.notify_one();
}
