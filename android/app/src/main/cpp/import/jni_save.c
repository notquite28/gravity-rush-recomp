#include <jni.h>
#include "gr_save.h"

JNIEXPORT jstring JNICALL Java_com_gravityport_app_VitaRawSave_nativeDecodeMixed(
    JNIEnv *env, jclass cls, jstring source, jstring output, jbyteArray key_bytes, jint plaintext_slots) {
    (void)cls;
    uint8_t keys[32];
    char error[256] = "";
    if (!key_bytes || (*env)->GetArrayLength(env, key_bytes) != sizeof keys) {
        return (*env)->NewStringUTF(env, "Invalid Vita savedata support material.");
    }
    const char *src = (*env)->GetStringUTFChars(env, source, NULL);
    if (!src) return NULL;
    const char *dst = (*env)->GetStringUTFChars(env, output, NULL);
    if (!dst) {
        (*env)->ReleaseStringUTFChars(env, source, src);
        return NULL;
    }

    (*env)->GetByteArrayRegion(env, key_bytes, 0, sizeof keys, (jbyte *)keys);
    int rc = 0;
    if (!(*env)->ExceptionCheck(env)) {
        rc = gr_save_decode(src, dst, keys, (uint32_t)plaintext_slots, error, sizeof error);
    }
    volatile uint8_t *wipe = keys;
    for (size_t i = 0; i < sizeof keys; i++) wipe[i] = 0;
    (*env)->ReleaseStringUTFChars(env, output, dst);
    (*env)->ReleaseStringUTFChars(env, source, src);
    return rc ? (*env)->NewStringUTF(env, error[0] ? error : "Could not decode Vita savedata.") : NULL;
}
