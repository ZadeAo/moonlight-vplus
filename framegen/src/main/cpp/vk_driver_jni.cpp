// Lightweight JNI entry points for VulkanDriverNative: loading libvkdriver.so
// alone must not pull in the full framegen pipeline.

#include <jni.h>

#include "vk_driver.h"

#include <string>

extern "C" JNIEXPORT jboolean JNICALL
Java_com_limelight_framegen_VulkanDriverNative_nativeSetDriverDir(
        JNIEnv *env, jclass /* clazz */, jstring jDriverDir) {
    std::string dir;
    if (jDriverDir != nullptr) {
        const char* raw = env->GetStringUTFChars(jDriverDir, nullptr);
        if (raw == nullptr) return JNI_FALSE;
        dir = raw;
        env->ReleaseStringUTFChars(jDriverDir, raw);
    }
    return mlvk_driver_apply_dir(dir.empty() ? nullptr : dir.c_str()) != 0 ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_limelight_framegen_VulkanDriverNative_nativeGetStatus(
        JNIEnv *env, jclass /* clazz */) {
    const int state = mlvk_driver_state();
    const char* status = "unopened";
    if (state == 1) {
        status = "custom";
    } else if (state == 2) {
        status = "system";
    } else if (state == 3) {
        status = "fallback";
    }
    return env->NewStringUTF(status);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_limelight_framegen_VulkanDriverNative_nativeGetActiveDir(
        JNIEnv *env, jclass /* clazz */) {
    char dir[2048] = {};
    mlvk_driver_active_dir(dir, sizeof dir);
    return env->NewStringUTF(dir);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_limelight_framegen_VulkanDriverNative_nativeIsRestartRequired(
        JNIEnv *env, jclass /* clazz */, jstring jDriverDir) {
    std::string dir;
    if (jDriverDir != nullptr) {
        const char* raw = env->GetStringUTFChars(jDriverDir, nullptr);
        if (raw == nullptr) return JNI_FALSE;
        dir = raw;
        env->ReleaseStringUTFChars(jDriverDir, raw);
    }
    return mlvk_driver_is_restart_required(dir.empty() ? nullptr : dir.c_str()) != 0
        ? JNI_TRUE : JNI_FALSE;
}
