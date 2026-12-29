// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "app/android_touch_timing.hpp"

#include <jni.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <limits>
#include <mutex>
#include <optional>
#include <utility>

namespace ilemu::android_touch_timing {
namespace {

struct ClockAnchor {
    std::int64_t host_ns;
    Uint64 sdl_ticks;

    [[nodiscard]] std::optional<Uint32> timestamp_at(std::int64_t source_ns) const
    {
        if (source_ns <= 0 || source_ns > host_ns)
            return std::nullopt;
        // SDL2 exposes only Uint32 milliseconds. Round once at the queue
        // boundary, retaining the Android uptime nanoseconds until then.
        const auto age_ms = static_cast<Uint64>(std::chrono::round<std::chrono::milliseconds>(
            std::chrono::nanoseconds { host_ns - source_ns }).count());
        if (age_ms > sdl_ticks ||
            age_ms > static_cast<Uint64>(std::numeric_limits<Sint32>::max()))
            return std::nullopt;
        return static_cast<Uint32>(sdl_ticks - age_ms);
    }
};

struct AndroidSample {
    SDL_TouchID device;
    SDL_FingerID finger;
    Uint32 expected_type;
    std::int64_t source_ns;
    float x;
    float y;
};

// The JNI and SDL display targets may lower TLS differently. Keep every access
// to this producer state in this translation unit.
thread_local std::optional<ClockAnchor> anchor;
thread_local std::optional<AndroidSample> sample;
std::atomic<bool> installed { false };
std::mutex wake_mutex;
std::function<void()> batch_wake;

int SDLCALL watch(void*, SDL_Event* event)
{
    // Pinned SDL 2.32.10 calls event watches after stamping, synchronously
    // on the pushing thread, and copies the resulting event into its queue.
    if (event->type != SDL_FINGERDOWN && event->type != SDL_FINGERMOTION &&
        event->type != SDL_FINGERUP)
        return 0;
    if (sample && event->type == sample->expected_type &&
        event->tfinger.touchId == sample->device &&
        event->tfinger.fingerId == sample->finger &&
        (event->type == SDL_FINGERUP ||
            (event->tfinger.x == sample->x && event->tfinger.y == sample->y))) {
        if (const auto ticks = anchor->timestamp_at(sample->source_ns))
            event->tfinger.timestamp = *ticks;
        // A cancellation keeps SDL's last coordinates for the contact.
        if (event->type == SDL_FINGERUP && event->tfinger.pressure != cancelled_pressure) {
            event->tfinger.x = sample->x;
            event->tfinger.y = sample->y;
        }
        sample.reset();
    }
    return 0;
}

} // namespace

void set_batch_wake(std::function<void()> wake)
{
    std::lock_guard lock { wake_mutex };
    batch_wake = std::move(wake);
}

void finish()
{
    sample.reset();
    anchor.reset();
    // SDL's event watch runs before insertion. The Java batch ends only
    // after the events have entered SDL's queue. Serialize the wake with
    // unregistration so the session can then destroy its adapters.
    std::lock_guard lock { wake_mutex };
    if (batch_wake)
        batch_wake();
}

bool begin_live_batch()
{
    if (!installed.load(std::memory_order_acquire) || anchor)
        return false;
    // Android MotionEvent uses the monotonic uptime clock. Pair that clock
    // with SDL's ticks for each batch to avoid drift across the two timers.
    using Clock = std::chrono::steady_clock;
    const auto before = Clock::now();
    const auto sdl_ticks = SDL_GetTicks64();
    const auto after = Clock::now();

    const auto host_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        (before + (after - before) / 2).time_since_epoch()).count();
    sample.reset();
    // A preempted clock read must not suppress cancellation or the batch wake.
    anchor = ClockAnchor { after - before > std::chrono::milliseconds { 1 } ? 0 : host_ns,
        sdl_ticks };
    return true;
}

void annotate(SDL_TouchID device, SDL_FingerID finger, Uint32 type,
    std::int64_t source_ns, float x, float y)
{
    sample.reset();
    if (!anchor || device == SDL_MOUSE_TOUCHID ||
        (type != SDL_FINGERDOWN && type != SDL_FINGERMOTION && type != SDL_FINGERUP))
        return;
    if (std::isfinite(x) && std::isfinite(y))
        sample = AndroidSample { device, finger, type, source_ns, x, y };
}

EventWatch::~EventWatch()
{
    stop();
}

void EventWatch::start()
{
    if (active_ || SDL_GetEventFilter(nullptr, nullptr))
        return;
    SDL_AddEventWatch(watch, nullptr);
    active_ = true;
    installed.store(true, std::memory_order_release);
}

void EventWatch::stop()
{
    if (!active_)
        return;
    installed.store(false, std::memory_order_release);
    SDL_DelEventWatch(watch, nullptr);
    active_ = false;
}

} // namespace ilemu::android_touch_timing

extern "C" JNIEXPORT void JNICALL Java_com_xxiao_ilemu_NativeBridge_notifyKeyInput(
    JNIEnv*, jobject)
{
    // dispatchKeyEvent has returned from SDL, so its queue is visible.
    ilemu::android_touch_timing::finish();
}

// Pinned SDL2 exports the same function it registers for SDLActivity.onNativeTouch.
// Call it directly to retain SDL's window locking, device setup and event filtering.
extern "C" JNIEXPORT void JNICALL Java_org_libsdl_app_SDLActivity_onNativeTouch(
    JNIEnv*, jclass, jint, jint, jint, jfloat, jfloat, jfloat);

extern "C" JNIEXPORT void JNICALL Java_com_xxiao_ilemu_NativeBridge_submitAndroidTouchBatch(
    JNIEnv* env, jobject, jclass activity, jintArray samples, jlongArray times, jint count)
{
    namespace timing = ilemu::android_touch_timing;
    constexpr jint stride = 6; // device, finger, action, raw float bits for x/y/pressure
    constexpr jint chunk = 32;
    if (!activity || !samples || !times || count <= 0 ||
        count > env->GetArrayLength(samples) / stride || count > env->GetArrayLength(times))
        return;

    // Never pin the Java heap across SDL's mutex or event watches.
    jint words[chunk * stride];
    jlong ns[chunk];
    const bool timed = timing::begin_live_batch();
    for (jint offset = 0; offset < count;) {
        const auto size = std::min(chunk, count - offset);
        env->GetIntArrayRegion(samples, offset * stride, size * stride, words);
        if (env->ExceptionCheck())
            break;
        if (timed) {
            env->GetLongArrayRegion(times, offset, size, ns);
            if (env->ExceptionCheck())
                break;
        }
        for (jint i = 0; i < size; ++i) {
            const auto* row = words + i * stride;
            const auto action = row[2];
            if (action < 0 || action > 2)
                continue;
            const auto x = std::bit_cast<jfloat>(row[3]);
            const auto y = std::bit_cast<jfloat>(row[4]);
            if (timed) {
                constexpr Uint32 types[] = { SDL_FINGERDOWN, SDL_FINGERUP, SDL_FINGERMOTION };
                timing::annotate(row[0], row[1], types[action], ns[i], x, y);
            }
            Java_org_libsdl_app_SDLActivity_onNativeTouch(env, activity,
                row[0], row[1], action, x, y, std::bit_cast<jfloat>(row[5]));
        }
        offset += size;
    }
    if (timed)
        timing::finish();
}
