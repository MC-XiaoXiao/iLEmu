// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "android_camera.hpp"
#include <jni.h>
#include <mutex>

namespace ilemu {
std::shared_ptr<CameraInput> android_camera()
{
    static auto camera = std::make_shared<CameraInput>();
    return camera;
}
}

namespace {
using namespace ilemu;
struct Receiver {
    JavaVM* vm { };
    jobject host { };
    jmethodID open { }, close { }, still { }, prepare { };
};
std::mutex receiver_mutex;
Receiver receiver;

template <class... Args>
void invoke(jmethodID Receiver::* method, CameraFacing facing, Args... args)
{
    std::unique_lock lock { receiver_mutex };
    if (!receiver.host)
        return;
    auto* vm = receiver.vm;
    JNIEnv* env = nullptr;
    const auto status =
        vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    const bool attach = status == JNI_EDETACHED;
    if (attach && vm->AttachCurrentThread(&env, nullptr) != JNI_OK)
        return;
    if (!env)
        return;
    const auto target = env->NewLocalRef(receiver.host);
    const auto id = receiver.*method;
    lock.unlock();
    if (target) {
        env->CallVoidMethod(
            target, id, static_cast<jint>(facing), static_cast<jint>(args)...);
        env->DeleteLocalRef(target);
    }
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
    if (attach)
        vm->DetachCurrentThread();
}

bool current(JNIEnv* env, jobject host)
{
    std::lock_guard lock { receiver_mutex };
    return receiver.host && env->IsSameObject(host, receiver.host);
}

std::span<const std::uint8_t> plane(JNIEnv* env, jobject buffer)
{
    if (!buffer)
        return { };
    const auto size = env->GetDirectBufferCapacity(buffer);
    if (size <= 0)
        return { };
    const auto* data =
        static_cast<const std::uint8_t*>(env->GetDirectBufferAddress(buffer));
    if (!data)
        return { };
    return { data, static_cast<std::size_t>(size) };
}
}

extern "C" JNIEXPORT void JNICALL Java_com_xxiao_ilemu_HostCamera_attach(
    JNIEnv* env, jobject host, jboolean microphone_allowed)
{
    Receiver next;
    if (env->GetJavaVM(&next.vm) != JNI_OK)
        return;
    const auto cls = env->GetObjectClass(host);
    if (!cls)
        return;
    next.prepare = env->GetMethodID(cls, "prepareStream", "(IIII)V");
    if (!next.prepare)
        return;
    next.open = env->GetMethodID(cls, "openStream", "(IIII)V");
    if (!next.open)
        return;
    next.close = env->GetMethodID(cls, "closeStream", "(I)V");
    if (!next.close)
        return;
    next.still = env->GetMethodID(cls, "requestStill", "(III)V");
    if (!next.still)
        return;
    next.host = env->NewGlobalRef(host);
    if (!next.host)
        return;
    {
        std::lock_guard lock { receiver_mutex };
        if (receiver.host)
            env->DeleteGlobalRef(receiver.host);
        receiver = next;
    }
    auto controller = std::make_shared<CameraStreamController>();
    controller->on_prepare_stream = [](CameraFacing f, CameraStreamConfig config) {
        invoke(&Receiver::prepare, f, config.width, config.height, config.fps);
    };
    controller->on_open_stream = [](CameraFacing f, CameraStreamConfig config) {
        invoke(&Receiver::open, f, config.width, config.height, config.fps);
    };
    controller->on_close_stream = [](CameraFacing f) {
        invoke(&Receiver::close, f);
    };
    controller->on_request_still = [](CameraFacing f, unsigned w, unsigned h) {
        invoke(&Receiver::still, f, w, h);
    };
    android_camera()->set_controller(std::move(controller));
    enable_camera_microphone(microphone_allowed == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL Java_com_xxiao_ilemu_HostCamera_detach(
    JNIEnv* env, jobject host)
{
    {
        std::lock_guard lock { receiver_mutex };
        if (!receiver.host || !env->IsSameObject(host, receiver.host))
            return;
        env->DeleteGlobalRef(receiver.host);
        receiver = { };
    }
    enable_camera_microphone(false);
    android_camera()->reset();
}

extern "C" JNIEXPORT void JNICALL Java_com_xxiao_ilemu_HostCamera_available(
    JNIEnv* env, jobject host, jint facing, jint orientation, jint w, jint h,
    jboolean autofocus, jboolean flash)
{
    if (facing < 0 || facing > 1 || orientation < 0 || orientation >= 360 ||
        orientation % 90 || w <= 0 || h <= 0)
        return;
    std::lock_guard lock { receiver_mutex };
    if (!receiver.host || !env->IsSameObject(host, receiver.host))
        return;
    android_camera()->set_device(static_cast<CameraFacing>(facing),
        { true, static_cast<unsigned>(orientation), static_cast<unsigned>(w),
            static_cast<unsigned>(h), autofocus == JNI_TRUE,
            flash == JNI_TRUE });
}

extern "C" JNIEXPORT void JNICALL Java_com_xxiao_ilemu_HostCamera_streamClosed(
    JNIEnv* env, jobject host, jint facing, jboolean failed)
{
    std::lock_guard lock { receiver_mutex };
    if (facing < 0 || facing > 1 || !receiver.host ||
        !env->IsSameObject(host, receiver.host))
        return;
    android_camera()->clear_frames(
        static_cast<CameraFacing>(facing), failed == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL Java_com_xxiao_ilemu_HostCamera_frame(
    JNIEnv* env, jobject host, jint facing, jint w, jint h, jint orientation,
    jlong timestamp, jobject y, jint ys, jobject u, jobject v, jint stride,
    jint step)
{
    if (facing < 0 || facing > 1 || w <= 0 || h <= 0 || timestamp <= 0 ||
        orientation < 0 || ys <= 0 || stride <= 0 || step <= 0 ||
        !current(env, host))
        return;
    // The mailbox checks each span through its last addressed sample, including
    // semiplanar views whose final row omits the trailing padding byte.
    android_camera()->publish_nv12(static_cast<CameraFacing>(facing),
        static_cast<unsigned>(w), static_cast<unsigned>(h),
        static_cast<unsigned>(orientation),
        static_cast<std::uint64_t>(timestamp), plane(env, y),
        static_cast<unsigned>(ys), plane(env, u), plane(env, v),
        static_cast<unsigned>(stride), static_cast<unsigned>(step));
}
