/* The profiler's bridge to the app (docs/profiling.md): GameActivity samples what only Android's
 * APIs give (battery current, voltage and temperature, the thermal status) once a second on its
 * own thread and hands it here; the capture writer (gpu/shim/bb_profile.cpp) puts it in the next
 * sample line. */
#ifdef __ANDROID__
#include <jni.h>
#include "gpu/shim/bb_profile.h"

JNIEXPORT jint JNICALL Java_dev_unchartedg2_game_GameActivity_nativeProfileMode(JNIEnv *env, jclass cls) {
    (void)env; (void)cls;
    return bbp_mode;
}

JNIEXPORT void JNICALL Java_dev_unchartedg2_game_GameActivity_nativeProfileDevice(
        JNIEnv *env, jclass cls, jstring json, jfloat temp, jfloat watts, jint thermal) {
    (void)cls;
    if (!bbp_mode || !json) return;
    const char *text = (*env)->GetStringUTFChars(env, json, NULL);
    if (!text) return;
    bbp_device(text, temp, watts, thermal);
    (*env)->ReleaseStringUTFChars(env, json, text);
}

JNIEXPORT void JNICALL Java_dev_unchartedg2_game_GameActivity_nativeProfileOverlay(JNIEnv *env, jclass cls,
                                                                                  jint level) {
    (void)env; (void)cls;
    if (bbp_mode && bbp_mode != 4) bbp_overlay = level < 0 ? 0 : level > 3 ? 3 : level;
}
#endif
