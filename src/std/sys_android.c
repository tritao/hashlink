/*
 * Copyright (C)2005-2018 Haxe Foundation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#include <hl.h>

#if defined(HL_MOBILE) && defined(HL_ANDROID)

#ifndef HL_ANDROID_ACTIVITY
#	define HL_ANDROID_ACTIVITY "org/haxe/HashLinkActivity"
#endif

#include <jni.h>
#include <android/log.h>
#include <pthread.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef HL_JNI_LOG_TAG
#define HL_JNI_LOG_TAG "HL_JNI"
#endif

#define HL_ANDROID_EXTERNAL_STORAGE_NOT_MOUNTED	(0)
#define HL_ANDROID_EXTERNAL_STORAGE_MOUNTED_RO	(1)
#define HL_ANDROID_EXTERNAL_STORAGE_MOUNTED_RW	(2 | HL_ANDROID_EXTERNAL_STORAGE_MOUNTED_RO)

/* #define LOGI(...)  __android_log_print(ANDROID_LOG_INFO,HL_JNI_LOG_TAG,__VA_ARGS__) */
/* #define LOGE(...)  __android_log_print(ANDROID_LOG_ERROR,HL_JNI_LOG_TAG,__VA_ARGS__) */
#define LOGI(...) do {} while (0)
#define LOGE(...) do {} while (0)

#ifndef HL_ANDROID_NO_JNI_ONLOAD
/* Forward declaration for JNI thread management */
static void hl_android_jni_thread_destructor(void*);

/* pthread key for proper JVM thread handling */
static pthread_key_t hl_java_thread_key;
static bool hl_java_thread_key_created = false;
#endif

/* Java VM reference */
static JavaVM* hl_java_vm;

/* Main activity */
static jclass hl_java_activity_class;

/* Method signatures */
static jmethodID hl_java_method_id_get_context;

/* Paths */
static char *hl_android_external_files_path = NULL;
static char *hl_android_internal_files_path = NULL;

/* Function to retrieve JNI environment, and dealing with threading */
static JNIEnv* hl_android_jni_get_env(void)
{
	JNIEnv *env = NULL;
	jint status;
	if (!hl_java_vm) {
		LOGE("JavaVM not initialized");
		return 0;
	}
	status = (*hl_java_vm)->GetEnv(hl_java_vm, (void**)&env, JNI_VERSION_1_4);
	if (status == JNI_OK) {
		return env;
	}
	if (status != JNI_EDETACHED) {
		LOGE("failed to get JNIEnv (status=%d)", (int)status);
		return 0;
	}
	if ((*hl_java_vm)->AttachCurrentThread(hl_java_vm, &env, NULL) != JNI_OK || !env) {
		LOGE("failed to attach current thread");
		return 0;
	}
#ifndef HL_ANDROID_NO_JNI_ONLOAD
	if (hl_java_thread_key_created) {
		pthread_setspecific(hl_java_thread_key, (void*)env);
	}
#endif
	return env;
}

#ifndef HL_ANDROID_NO_JNI_ONLOAD
/* JNI_OnLoad is automatically called when loading shared library through System.loadLibrary() Java call */
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved)
{
	(void)reserved;
	JNIEnv *env;
	jclass cls;

	hl_java_vm = vm;
	if ((*hl_java_vm)->GetEnv(hl_java_vm, (void**) &env, JNI_VERSION_1_4) != JNI_OK || !env) {
		__android_log_print(ANDROID_LOG_ERROR, HL_JNI_LOG_TAG, "Failed to get the environment using GetEnv()");
		return -1;
	}

	/* Create pthread "destructor" pthread key to detach properly all threads */
	if (pthread_key_create(&hl_java_thread_key, hl_android_jni_thread_destructor) != 0) {
		__android_log_print(ANDROID_LOG_ERROR, HL_JNI_LOG_TAG, "Error initializing pthread key");
	} else {
		hl_java_thread_key_created = true;
	}

	/* Try to retrieve local reference to our Activity class; custom hosts may not define HL_ANDROID_ACTIVITY. */
	cls = (*env)->FindClass(env, HL_ANDROID_ACTIVITY);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		cls = NULL;
	}
	if (!cls) {
		LOGI("Optional HashLink Activity class %s not present", HL_ANDROID_ACTIVITY);
		return JNI_VERSION_1_4;
	}

	/* Create a global reference for our Activity class */
	hl_java_activity_class = (jclass)((*env)->NewGlobalRef(env, cls));
	(*env)->DeleteLocalRef(env, cls);
	if (!hl_java_activity_class) {
		return JNI_VERSION_1_4;
	}

	/* Retrieve the getContext() method id */
	hl_java_method_id_get_context = (*env)->GetStaticMethodID(env, hl_java_activity_class, "getContext","()Landroid/content/Context;");
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		hl_java_method_id_get_context = NULL;
	}
	if (!hl_java_method_id_get_context) {
		LOGI("Optional getContext() method not found on %s", HL_ANDROID_ACTIVITY);
	}

	return JNI_VERSION_1_4;
}
#endif

#ifndef HL_ANDROID_NO_JNI_ONLOAD
static void hl_android_jni_thread_destructor(void* value)
{
	/* The thread is being destroyed, detach it from the Java VM and set the hl_java_thread_key value to NULL as required */
	JNIEnv *env = (JNIEnv*) value;
	if (env != NULL && hl_java_vm != NULL) {
		(*hl_java_vm)->DetachCurrentThread(hl_java_vm);
		pthread_setspecific(hl_java_thread_key, NULL);
	}
}
#endif

static int hl_sys_android_get_external_storage_state(void)
{
	jmethodID mid;
	jclass cls = NULL;
	jstring stateString = NULL;
	const char *state;
	int status = HL_ANDROID_EXTERNAL_STORAGE_NOT_MOUNTED;

	JNIEnv *env = hl_android_jni_get_env();
	if (!env) {
		LOGE("Couldn't get Android JNIEnv !");
		return status;
	}

	cls = (*env)->FindClass(env, "android/os/Environment");
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		goto cleanup;
	}
	if (!cls) {
		goto cleanup;
	}

	mid = (*env)->GetStaticMethodID(env, cls, "getExternalStorageState", "()Ljava/lang/String;");
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		goto cleanup;
	}
	if (!mid) {
		goto cleanup;
	}

	stateString = (jstring)(*env)->CallStaticObjectMethod(env, cls, mid);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		goto cleanup;
	}
	if (!stateString) {
		LOGE("Call to getExternalStorageState failed");
		goto cleanup;
	}

	state = (*env)->GetStringUTFChars(env, stateString, NULL);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
	}
	if (state) {
		if (strcmp(state, "mounted") == 0) {
			status = HL_ANDROID_EXTERNAL_STORAGE_MOUNTED_RW;
		} else if (strcmp(state, "mounted_ro") == 0) {
			status = HL_ANDROID_EXTERNAL_STORAGE_MOUNTED_RO;
		}
		(*env)->ReleaseStringUTFChars(env, stateString, state);
	}

cleanup:
	if (stateString) (*env)->DeleteLocalRef(env, stateString);
	if (cls) (*env)->DeleteLocalRef(env, cls);

	return status;
}

static char* hl_sys_android_get_absolute_path_from(const char* method, const char* signature)
{
	jmethodID mid;
	jobject context = NULL;
	jclass contextClass = NULL;
	jobject fileObject = NULL;
	jclass fileClass = NULL;
	jstring pathString = NULL;
	const char *path;
	char* retrievedPath = NULL;

	JNIEnv *env = hl_android_jni_get_env();
	if (!env || !hl_java_activity_class || !hl_java_method_id_get_context) {
		LOGE("Couldn't get Android JNIEnv or Activity context method!");
		return NULL;
	}

	context = (*env)->CallStaticObjectMethod(env, hl_java_activity_class, hl_java_method_id_get_context);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		goto cleanup;
	}
	if (!context) {
		LOGE("Couldn't get Android context!");
		goto cleanup;
	}

	contextClass = (*env)->GetObjectClass(env, context);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		goto cleanup;
	}
	if (!contextClass) {
		goto cleanup;
	}

	mid = (*env)->GetMethodID(env, contextClass, method, signature);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		goto cleanup;
	}
	if (!mid) {
		LOGE("Couldn't find %s%s on the specified context", method, signature);
		goto cleanup;
	}

	if (signature[0] == '(' && signature[1] == ')') {
		fileObject = (*env)->CallObjectMethod(env, context, mid);
	} else {
		fileObject = (*env)->CallObjectMethod(env, context, mid, (jobject)NULL);
	}
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		goto cleanup;
	}
	if (!fileObject) {
		LOGE("Couldn't call %s%s on the specified context", method, signature);
		goto cleanup;
	}

	fileClass = (*env)->GetObjectClass(env, fileObject);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		goto cleanup;
	}
	if (!fileClass) {
		goto cleanup;
	}

	mid = (*env)->GetMethodID(env, fileClass, "getAbsolutePath", "()Ljava/lang/String;");
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		goto cleanup;
	}
	if (!mid) {
		goto cleanup;
	}

	pathString = (jstring)(*env)->CallObjectMethod(env, fileObject, mid);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		goto cleanup;
	}
	if (!pathString) {
		LOGE("Couldn't retrieve absolute path");
		goto cleanup;
	}

	/* Retrieve as C string */
	path = (*env)->GetStringUTFChars(env, pathString, NULL);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
	}
	if (path) {
		retrievedPath = strdup(path);
		(*env)->ReleaseStringUTFChars(env, pathString, path);
	}

cleanup:
	if (pathString) (*env)->DeleteLocalRef(env, pathString);
	if (fileClass) (*env)->DeleteLocalRef(env, fileClass);
	if (fileObject) (*env)->DeleteLocalRef(env, fileObject);
	if (contextClass) (*env)->DeleteLocalRef(env, contextClass);
	if (context) (*env)->DeleteLocalRef(env, context);

	return retrievedPath;
}

static const char* hl_sys_android_get_external_storage_path(void)
{
	/* Make sure external storage is mounted (at least read-only) */
	if (hl_sys_android_get_external_storage_state()==HL_ANDROID_EXTERNAL_STORAGE_NOT_MOUNTED)
		return NULL;

	if (!hl_android_external_files_path) {
		hl_android_external_files_path = hl_sys_android_get_absolute_path_from("getExternalFilesDir", "(Ljava/lang/String;)Ljava/io/File;");
	}

	return hl_android_external_files_path;
}

static const char* hl_sys_android_get_internal_storage_path(void)
{
	/* Internal storage is always available */
	if (!hl_android_internal_files_path) {
		hl_android_internal_files_path = hl_sys_android_get_absolute_path_from("getFilesDir", "()Ljava/io/File;");
	}

	return hl_android_internal_files_path;
}

const char *hl_sys_special( const char *key ) {
	if (strcmp(key, "android_external_storage_path")==0)
		return hl_sys_android_get_external_storage_path();
	else if (strcmp(key, "android_internal_storage_path")==0)
		return hl_sys_android_get_internal_storage_path();
	else
		hl_error("Unknown sys_special key");
	return NULL;
}

DEFINE_PRIM(_BYTES, sys_special, _BYTES);

#endif