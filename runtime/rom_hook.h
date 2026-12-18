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

#ifndef ART_RUNTIME_ROM_HOOK_H_
#define ART_RUNTIME_ROM_HOOK_H_

#include <atomic>
#include <cstdint>

#include <jni.h>

#include "base/locks.h"
#include "base/macros.h"
#include "jvalue.h"

namespace art HIDDEN {

class ArtMethod;
class ScopedObjectAccessAlreadyRunnable;
class ShadowFrame;
class Thread;

namespace rom_hook {

extern std::atomic<bool> g_rom_hooks_active;

ALWAYS_INLINE inline bool IsActive() {
  return g_rom_hooks_active.load(std::memory_order_acquire);
}

bool IsHooked(ArtMethod* method);

bool EnableForProcess(const ScopedObjectAccessAlreadyRunnable& soa, ArtMethod* dispatch_method)
    REQUIRES_SHARED(Locks::mutator_lock_);

int64_t HookMethod(const ScopedObjectAccessAlreadyRunnable& soa, ArtMethod* target)
    REQUIRES_SHARED(Locks::mutator_lock_);

jobject InvokeOriginal(const ScopedObjectAccessAlreadyRunnable& soa,
                       int64_t hook_id,
                       jobject java_receiver,
                       jobjectArray java_args)
    REQUIRES_SHARED(Locks::mutator_lock_);

bool DeoptimizeMethod(const ScopedObjectAccessAlreadyRunnable& soa, ArtMethod* target)
    REQUIRES_SHARED(Locks::mutator_lock_);

bool TryDispatchHook(Thread* self,
                     ArtMethod* method,
                     ShadowFrame& shadow_frame,
                     JValue* result)
    REQUIRES_SHARED(Locks::mutator_lock_);

}  // namespace rom_hook
}  // namespace art

#endif  // ART_RUNTIME_ROM_HOOK_H_
