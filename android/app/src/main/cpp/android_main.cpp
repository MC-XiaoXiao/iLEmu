// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#if defined(__ANDROID__)
#include <malloc.h>
#endif

#include "android_host.hpp"
#include "android_camera.hpp"
#include "android_sensors.hpp"
#include "app/command_line.hpp"
#include "app/sdl_display.hpp"
#include "debug/control_channel.hpp"
#include "runtime/application_installation.hpp"
#include "foundation/jit_artifact.hpp"
#include "foundation/jit_native_cache.hpp"

#include <SDL.h>
#include <SDL_system.h>
#include <android/log.h>
#include <android/choreographer.h>
#include <chrono>
#include "foundation/android_display_clock.hpp"
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <jni.h>
#include <pthread.h>
#include <string>
#include <system_error>
#include <unistd.h>

namespace ilemu {
void request_native_memory_trim() noexcept;
void reclaim_published_surface_frames();
}

namespace {
std::atomic<bool> stop_requested { false };
std::atomic<bool> running { false };

// NativeBridge is process-wide. Cache its class on the Java caller thread so
// background cache writers can call the same class loader through SDL's JNI env.
jclass native_bridge_class {};
jmethodID native_cache_mac {};

std::optional<std::array<std::byte, 32>> authenticate_native_cache(
    std::span<const std::byte> message)
{
    auto* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
    if (!env || env->PushLocalFrame(2) < 0) {
        if (env) env->ExceptionClear();
        return std::nullopt;
    }
    std::optional<std::array<std::byte, 32>> mac;
    const auto length = static_cast<jsize>(message.size());
    const auto input = env->NewByteArray(length);
    if (input) {
        env->SetByteArrayRegion(input, 0, length,
            reinterpret_cast<const jbyte*>(message.data()));
        if (!env->ExceptionCheck()) {
            const auto tag = static_cast<jbyteArray>(env->CallStaticObjectMethod(
                native_bridge_class, native_cache_mac, input));
            if (tag && env->GetArrayLength(tag) == 32) {
                env->GetByteArrayRegion(tag, 0, 32,
                    reinterpret_cast<jbyte*>(mac.emplace().data()));
            }
        }
    }
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        mac.reset();
    }
    env->PopLocalFrame(nullptr);
    return mac;
}

void redirect_native_log(const std::filesystem::path& path)
{
    std::fflush(stderr);
    std::fflush(stdout);
    const int fd = ::open(path.c_str(),
        O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0)
        throw std::system_error(errno, std::generic_category(), "Open native log");
    int error = 0;
    for (const int target : { STDERR_FILENO, STDOUT_FILENO }) {
        // Keep standard descriptors occupied: freopen's close/open interval
        // lets Android's other threads claim them for their own resources.
        while (::dup2(fd, target) < 0) {
            if (errno != EINTR) {
                error = errno;
                break;
            }
        }
    }
    if (fd != STDERR_FILENO && fd != STDOUT_FILENO)
        ::close(fd);
    if (error != 0)
        throw std::system_error(error, std::generic_category(), "Redirect native log");
    for (auto* stream : { stderr, stdout }) {
        std::clearerr(stream);
        setvbuf(stream, nullptr, _IOLBF, 0);
    }
}

bool send_command(const char* path, const char* command)
{
    const int fd = ::open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return false;
    std::string line { command };
    line += '\n';
    const auto count = ::write(fd, line.data(), line.size());
    ::close(fd);
    return count == static_cast<ssize_t>(line.size());
}
}

namespace {
// Both JNI lifecycle calls and callbacks run on the Activity main looper.
// At most one outstanding callback. Epoch prevents reuse after pause/resume.
AChoreographer* panel_source {};
std::uintptr_t panel_epoch {};

void post_panel_frame(long delay_ms = 0);
void panel_frame(std::int64_t ns, void* data)
{
    if (!panel_source || reinterpret_cast<std::uintptr_t>(data) != panel_epoch)
        return;
    const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    post_panel_frame(ilemu::android_display_clock.observe(ns, now));
}

void post_panel_frame(long delay_ms)
{
    auto* token = reinterpret_cast<void*>(panel_epoch);
    // API 24 supplies the full monotonic timestamp on the arm64 host.
    static_assert(sizeof(long) == sizeof(std::int64_t));
    AChoreographer_postFrameCallbackDelayed(panel_source,
        [](long ns, void* data) { panel_frame(ns, data); }, token, delay_ms);
}
}

extern "C" JNIEXPORT void JNICALL Java_com_xxiao_ilemu_NativeBridge_observePanel(
    JNIEnv*, jobject, jboolean enabled)
{
    if ((panel_source != nullptr) == (enabled == JNI_TRUE))
        return;
    ++panel_epoch;
    ilemu::android_display_clock.reset();
    panel_source = enabled ? AChoreographer_getInstance() : nullptr;
    if (panel_source)
        post_panel_frame();
}

extern "C" JNIEXPORT void JNICALL Java_com_xxiao_ilemu_NativeBridge_setSurfaceAvailable(
    JNIEnv*, jobject, jboolean available)
{
    ilemu::SdlDisplay::set_android_surface_available(available == JNI_TRUE);
}

extern "C" JNIEXPORT jboolean JNICALL Java_com_xxiao_ilemu_NativeBridge_isRunning(
    JNIEnv*, jobject)
{
    return running.load() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL Java_com_xxiao_ilemu_NativeBridge_prepare(
    JNIEnv* env, jobject bridge, jstring directory)
{
    if (running.load())
        return JNI_FALSE;
    if (!native_bridge_class) {
        const auto type = env->GetObjectClass(bridge);
        if (type) {
            native_cache_mac = env->GetStaticMethodID(type, "authenticateNativeCache", "([B)[B");
            if (native_cache_mac)
                native_bridge_class = static_cast<jclass>(env->NewGlobalRef(type));
        }
        if (env->ExceptionCheck())
            env->ExceptionClear();
    }
    if (native_bridge_class) {
        const char* path = env->GetStringUTFChars(directory, nullptr);
        if (!path)
            return JNI_FALSE;
        ilemu::configure_jit_native_cache(path, authenticate_native_cache);
        env->ReleaseStringUTFChars(directory, path);
    }
    stop_requested.store(false);
    ilemu::android_camera()->reset();
    ilemu::android_sensors()->reset();
    ilemu::JitArtifactStore::begin_native_session_retention();
    return JNI_TRUE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_xxiao_ilemu_NativeBridge_suspendNativeSessionRetention(JNIEnv*, jobject)
{
    // The Activity calls this on its UI thread. Leave VM work to the
    // control owner and frame destruction to the reclamation executor.
    ilemu::request_native_memory_trim();
    ilemu::JitArtifactStore::suspend_native_session_retention();
}

extern "C" JNIEXPORT void JNICALL
Java_com_xxiao_ilemu_NativeBridge_reclaimNativeSessionRetention(JNIEnv*, jobject)
{
    ilemu::reclaim_published_surface_frames();
    ilemu::JitArtifactStore::reclaim_native_session_retention();
}

extern "C" JNIEXPORT jboolean JNICALL Java_com_xxiao_ilemu_NativeBridge_command(
    JNIEnv* env, jobject, jstring path, jstring command, jboolean stop)
{
    if (stop) {
        stop_requested.store(true);
        // Match SdlDisplay's retained wake for a window-only idle owner.
        // Keep commands before SDL initialization/after shutdown unchanged.
        if (SDL_WasInit(SDL_INIT_EVENTS) != 0) {
            SDL_Event wake { };
            wake.type = SDL_USEREVENT;
            SDL_PushEvent(&wake);
        }
    }
    const char* file = env->GetStringUTFChars(path, nullptr);
    if (!file)
        return JNI_FALSE;
    const char* text = env->GetStringUTFChars(command, nullptr);
    const bool sent = text && send_command(file, text);
    if (sent && !stop)
        ilemu::notify_android_control_input();
    if (text)
        env->ReleaseStringUTFChars(command, text);
    env->ReleaseStringUTFChars(path, file);
    return sent ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jint JNICALL Java_com_xxiao_ilemu_NativeBridge_installApplication(
    JNIEnv* env, jobject, jstring directory)
{
    using Status = ilemu::ApplicationInstallStatus;
    try {
        auto request = std::make_shared<ilemu::ApplicationInstallRequest>();
        const char* path = env->GetStringUTFChars(directory, nullptr);
        if (!path)
            return static_cast<jint>(Status::StorageError);
        request->stage = path;
        env->ReleaseStringUTFChars(directory, path);
        auto result = request->result.get_future();
        ilemu::LiveControlCommand command;
        command.kind = ilemu::LiveControlCommandKind::InstallApplication;
        const std::weak_ptr pending { request };
        command.installation = std::move(request);
        if (!running.load() || stop_requested.load() ||
            !ilemu::post_android_control(std::move(command)))
            return static_cast<jint>(Status::NotReady);
        // Only the installer's IO worker waits. Session teardown drops any
        // unhandled command or guest continuation and breaks the promise.
        if (result.wait_for(std::chrono::seconds { 45 }) == std::future_status::timeout) {
            // Do not let cleanup race a delayed control command or an in-flight move.
            if (auto active = pending.lock()) {
                const std::lock_guard lock { active->mutex };
                active->expired = true;
                return static_cast<jint>(active->published ?
                    Status::RegistrationFailed : Status::NotReady);
            }
        }
        return static_cast<jint>(result.get());
    } catch (const std::future_error&) {
        return static_cast<jint>(Status::NotReady);
    } catch (const std::exception& error) {
        __android_log_print(ANDROID_LOG_ERROR, "iLEmu", "Install IPA: %s", error.what());
        return static_cast<jint>(Status::StorageError);
    }
}

extern "C" int SDL_main(int argc, char** argv)
{
    if (running.exchange(true))
        return 1;
#if defined(__ANDROID__) && defined(M_DECAY_TIME)
    mallopt(M_DECAY_TIME, 1);
#endif
    pthread_setname_np(pthread_self(), "ilemu-sdl");
    struct RunningGuard {
        ~RunningGuard()
        {
            // Drain a pressure-invalidated pool if queued host work was
            // cancelled during shutdown. A valid warm pool is left intact.
            ilemu::JitArtifactStore::reclaim_native_session_retention();
            running.store(false);
        }
    } guard;
    try {
        const auto* storage = SDL_AndroidGetInternalStoragePath();
        if (!storage)
            throw std::runtime_error("Android internal storage is unavailable");
        const std::filesystem::path files { storage };
        redirect_native_log(files / "native.log");
        // A background transition must allow the command loop to consume quit.
        SDL_SetHint(SDL_HINT_ANDROID_BLOCK_ON_PAUSE, "0");
        SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
        ilemu::AndroidHost host { files / "control.fifo", stop_requested };
        if (stop_requested.load())
            return 0;
        __android_log_print(ANDROID_LOG_INFO, "iLEmu",
            "Native command starting; host page size=%ld",
            sysconf(_SC_PAGESIZE));
        const auto result = ilemu::run_command_line(argc, argv, host);
        __android_log_print(
            ANDROID_LOG_INFO, "iLEmu", "Native command finished: %d", result);
        return result;
    } catch (const std::exception& error) {
        __android_log_print(ANDROID_LOG_ERROR, "iLEmu", "%s", error.what());
        std::fprintf(stderr, "ilemu: %s\n", error.what());
        return 1;
    }
}
