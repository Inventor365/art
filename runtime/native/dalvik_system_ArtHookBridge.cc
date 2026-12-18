/*
 * Copyright (C) 2026 Lunaris AOSP
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "dalvik_system_ArtHookBridge.h"

#include "nativehelper/jni_macros.h"

#include "art_method-inl.h"
#include "native_util.h"
#include "rom_hook.h"
#include "scoped_thread_state_change-inl.h"

namespace art HIDDEN {

static jboolean ArtHookBridge_enableForProcess(JNIEnv* env, jclass, jobject javaDispatchMethod) {
  ScopedObjectAccess soa(env);
  if (javaDispatchMethod == nullptr) {
    return JNI_FALSE;
  }
  ArtMethod* dispatch = ArtMethod::FromReflectedMethod(soa, javaDispatchMethod);
  return rom_hook::EnableForProcess(soa, dispatch) ? JNI_TRUE : JNI_FALSE;
}

static jlong ArtHookBridge_hookMethod(JNIEnv* env, jclass, jobject javaTarget) {
  ScopedObjectAccess soa(env);
  if (javaTarget == nullptr) {
    return 0;
  }
  ArtMethod* target = ArtMethod::FromReflectedMethod(soa, javaTarget);
  return static_cast<jlong>(rom_hook::HookMethod(soa, target));
}

static jobject ArtHookBridge_invokeOriginal(JNIEnv* env,
                                            jclass,
                                            jlong hookId,
                                            jobject javaReceiver,
                                            jobjectArray javaArgs) {
  ScopedObjectAccess soa(env);
  return rom_hook::InvokeOriginal(soa, static_cast<int64_t>(hookId), javaReceiver, javaArgs);
}

static jboolean ArtHookBridge_deoptimizeMethod(JNIEnv* env, jclass, jobject javaTarget) {
  ScopedObjectAccess soa(env);
  if (javaTarget == nullptr) {
    return JNI_FALSE;
  }
  ArtMethod* target = ArtMethod::FromReflectedMethod(soa, javaTarget);
  return rom_hook::DeoptimizeMethod(soa, target) ? JNI_TRUE : JNI_FALSE;
}

static jboolean ArtHookBridge_isMethodHooked(JNIEnv* env, jclass, jobject javaTarget) {
  ScopedObjectAccess soa(env);
  if (javaTarget == nullptr) {
    return JNI_FALSE;
  }
  ArtMethod* target = ArtMethod::FromReflectedMethod(soa, javaTarget);
  return rom_hook::IsHooked(target) ? JNI_TRUE : JNI_FALSE;
}

static JNINativeMethod gMethods[] = {
  NATIVE_METHOD(ArtHookBridge, enableForProcess, "(Ljava/lang/reflect/Method;)Z"),
  NATIVE_METHOD(ArtHookBridge, hookMethod, "(Ljava/lang/reflect/Executable;)J"),
  NATIVE_METHOD(ArtHookBridge, invokeOriginal, "(JLjava/lang/Object;[Ljava/lang/Object;)Ljava/lang/Object;"),
  NATIVE_METHOD(ArtHookBridge, deoptimizeMethod, "(Ljava/lang/reflect/Executable;)Z"),
  NATIVE_METHOD(ArtHookBridge, isMethodHooked, "(Ljava/lang/reflect/Executable;)Z"),
};

void register_dalvik_system_ArtHookBridge(JNIEnv* env) {
  REGISTER_NATIVE_METHODS("dalvik/system/ArtHookBridge");
}

}  // namespace art
