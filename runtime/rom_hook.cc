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

#include "rom_hook.h"

#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include <android-base/logging.h>

#include "art_method-inl.h"
#include "base/pointer_size.h"
#include "class_linker-inl.h"
#include "class_root-inl.h"
#include "common_throws.h"
#include "dex/code_item_accessors-inl.h"
#include "dex/primitive.h"
#include "entrypoints/runtime_asm_entrypoints.h"
#include "gc/heap.h"
#include "handle_scope-inl.h"
#include "instrumentation.h"
#include "interpreter/shadow_frame-inl.h"
#include "jit/jit.h"
#include "jit/jit_code_cache.h"
#include "jvalue-inl.h"
#include "linear_alloc.h"
#include "mirror/class-inl.h"
#include "mirror/object-inl.h"
#include "mirror/object_array-alloc-inl.h"
#include "mirror/object_array-inl.h"
#include "oat/oat_file_manager.h"
#include "reflection.h"
#include "runtime-inl.h"
#include "scoped_thread_state_change-inl.h"
#include "stack.h"
#include "thread-inl.h"
#include "thread_list.h"

namespace art HIDDEN {
namespace rom_hook {

namespace {

struct HookRecord {
  ArtMethod* target;
  ArtMethod* backup;
  int64_t hook_id;
};

std::shared_mutex g_hook_mutex;
std::unordered_map<ArtMethod*, HookRecord> g_hooks_by_target;
std::unordered_map<int64_t, HookRecord> g_hooks_by_id;
std::atomic<int64_t> g_next_hook_id{1};
std::atomic<ArtMethod*> g_dispatch_method{nullptr};

class DeoptimizeAllAotMethodsVisitor : public ClassVisitor {
 public:
  explicit DeoptimizeAllAotMethodsVisitor(instrumentation::Instrumentation* instrumentation)
      : instrumentation_(instrumentation) {}

  bool operator()(ObjPtr<mirror::Class> klass) override REQUIRES(Locks::mutator_lock_) {
    Runtime* runtime = Runtime::Current();
    PointerSize pointer_size = runtime->GetClassLinker()->GetImagePointerSize();
    gc::Heap* heap = runtime->GetHeap();
    OatFileManager& oat_manager = runtime->GetOatFileManager();
    jit::Jit* jit = runtime->GetJit();

    for (auto& m : klass->GetMethods(pointer_size)) {
      if (!m.IsInvokable() || m.IsNative() || m.IsProxyMethod()) {
        continue;
      }
      if (IsHooked(&m)) {
        continue;
      }
      const void* code = m.GetEntryPointFromQuickCompiledCode();
      bool deopt = heap->IsInBootImageOatFile(code) || oat_manager.ContainsPc(code);
      if (!deopt && jit != nullptr && jit->GetCodeCache()->IsInZygoteExecSpace(code)) {
        deopt = true;
      }
      if (m.IsPreCompiled()) {
        m.ClearPreCompiled();
        deopt = true;
      }
      if (deopt) {
        instrumentation_->ReinitializeMethodsCode(&m);
      }
      m.ClearMemorySharedMethod();
    }
    return true;
  }

 private:
  instrumentation::Instrumentation* const instrumentation_;
};

void ForceMethodToInterpreter(ArtMethod* method, PointerSize ptr_size)
    REQUIRES(Locks::mutator_lock_) {
  if (method->IsIntrinsic()) {
    method->SetNotIntrinsic();
  }
  if (method->IsPreCompiled()) {
    method->ClearPreCompiled();
  }
  if (!method->IsMiranda()) {
    method->SetDontCompile();
  }
  method->ClearNterpEntryPointFastPathFlag();
  method->ClearNterpInvokeFastPathFlag();
  method->SetEntryPointFromQuickCompiledCodePtrSize(GetQuickToInterpreterBridge(), ptr_size);
}

}  // namespace

std::atomic<bool> g_rom_hooks_active{false};

bool IsHooked(ArtMethod* method) {
  if (LIKELY(!IsActive()) || method == nullptr) {
    return false;
  }
  std::shared_lock<std::shared_mutex> lock(g_hook_mutex);
  return g_hooks_by_target.find(method) != g_hooks_by_target.end();
}

bool EnableForProcess(const ScopedObjectAccessAlreadyRunnable& soa, ArtMethod* dispatch_method) {
  if (dispatch_method == nullptr || !dispatch_method->IsStatic()) {
    return false;
  }
  Thread* self = soa.Self();
  Runtime* runtime = Runtime::Current();
  ClassLinker* class_linker = runtime->GetClassLinker();

  {
    StackHandleScope<1> hs(self);
    Handle<mirror::Class> h_class(hs.NewHandle(dispatch_method->GetDeclaringClass()));
    if (!class_linker->EnsureInitialized(self, h_class, /*can_init_fields=*/true,
                                         /*can_init_parents=*/true)) {
      return false;
    }
  }

  g_dispatch_method.store(dispatch_method, std::memory_order_release);

  {
    ScopedThreadSuspension sts(self, ThreadState::kNative);
    ScopedSuspendAll ssa(__FUNCTION__);
    DeoptimizeAllAotMethodsVisitor visitor(runtime->GetInstrumentation());
    class_linker->VisitClasses(&visitor);
    jit::Jit* jit = runtime->GetJit();
    if (jit != nullptr) {
      jit->GetCodeCache()->InvalidateAllCompiledCode();
    }
  }

  g_rom_hooks_active.store(true, std::memory_order_release);
  LOG(INFO) << "RomHook: enabled native ART hooking for process";
  return true;
}

int64_t HookMethod(const ScopedObjectAccessAlreadyRunnable& soa, ArtMethod* target) {
  if (target == nullptr || !target->IsInvokable() || target->IsAbstract() ||
      target->IsProxyMethod() || target->IsNative() || target->IsMiranda()) {
    return 0;
  }
  if (g_dispatch_method.load(std::memory_order_acquire) == nullptr) {
    return 0;
  }

  {
    ScopedAssertNoThreadSuspension sants("RomHookCheckExisting");
    std::shared_lock<std::shared_mutex> lock(g_hook_mutex);
    auto it = g_hooks_by_target.find(target);
    if (it != g_hooks_by_target.end()) {
      return it->second.hook_id;
    }
  }

  Thread* self = soa.Self();
  Runtime* runtime = Runtime::Current();
  ClassLinker* class_linker = runtime->GetClassLinker();
  PointerSize ptr_size = class_linker->GetImagePointerSize();

  // Ensure the declaring class is initialized before modifying entrypoints so
  // ClassLinker::FixupStaticTrampolines cannot race with this hook.
  {
    StackHandleScope<1> hs(self);
    Handle<mirror::Class> h_class(hs.NewHandle(target->GetDeclaringClass()));
    if (!class_linker->EnsureInitialized(self, h_class, /*can_init_fields=*/true,
                                         /*can_init_parents=*/true)) {
      return 0;
    }
  }

  // Allocate GC-tracked backup ArtMethod in LinearAlloc before suspending threads.
  size_t method_size = ArtMethod::Size(ptr_size);
  void* mem = runtime->GetLinearAlloc()->Alloc(self, method_size, LinearAllocKind::kArtMethod);
  if (mem == nullptr) {
    return 0;
  }
  ArtMethod* backup = reinterpret_cast<ArtMethod*>(mem);

  int64_t assigned_id = 0;
  {
    ScopedThreadSuspension sts(self, ThreadState::kNative);
    ScopedSuspendAll ssa(__FUNCTION__);

    {
      std::unique_lock<std::shared_mutex> lock(g_hook_mutex);
      auto it = g_hooks_by_target.find(target);
      if (it != g_hooks_by_target.end()) {
        assigned_id = it->second.hook_id;
      } else {
        backup->CopyFrom(target, ptr_size);
        ForceMethodToInterpreter(backup, ptr_size);
        ForceMethodToInterpreter(target, ptr_size);

        assigned_id = g_next_hook_id.fetch_add(1, std::memory_order_relaxed);
        HookRecord record{target, backup, assigned_id};
        g_hooks_by_target.emplace(target, record);
        g_hooks_by_id.emplace(assigned_id, record);
      }
    }

    jit::Jit* jit = runtime->GetJit();
    if (jit != nullptr) {
      jit->GetCodeCache()->InvalidateAllCompiledCode();
    }
  }

  g_rom_hooks_active.store(true, std::memory_order_release);
  return assigned_id;
}

bool DeoptimizeMethod(const ScopedObjectAccessAlreadyRunnable& soa, ArtMethod* target) {
  if (target == nullptr || !target->IsInvokable() || target->IsAbstract() ||
      target->IsProxyMethod() || target->IsNative() || target->IsMiranda()) {
    return false;
  }
  Thread* self = soa.Self();
  Runtime* runtime = Runtime::Current();
  PointerSize ptr_size = runtime->GetClassLinker()->GetImagePointerSize();

  {
    ScopedThreadSuspension sts(self, ThreadState::kNative);
    ScopedSuspendAll ssa(__FUNCTION__);
    ForceMethodToInterpreter(target, ptr_size);
    jit::Jit* jit = runtime->GetJit();
    if (jit != nullptr) {
      jit->GetCodeCache()->InvalidateAllCompiledCode();
    }
  }
  return true;
}

bool TryDispatchHook(Thread* self,
                     ArtMethod* method,
                     ShadowFrame& shadow_frame,
                     JValue* result) {
  int64_t hook_id = 0;
  {
    ScopedAssertNoThreadSuspension sants("RomHookDispatchLookup");
    std::shared_lock<std::shared_mutex> lock(g_hook_mutex);
    auto it = g_hooks_by_target.find(method);
    if (LIKELY(it == g_hooks_by_target.end())) {
      return false;
    }
    hook_id = it->second.hook_id;
  }

  ArtMethod* dispatch_method = g_dispatch_method.load(std::memory_order_acquire);
  if (UNLIKELY(dispatch_method == nullptr)) {
    return false;
  }

  CodeItemDataAccessor accessor(method->DexInstructionData());
  uint32_t shorty_len = 0;
  const char* shorty = method->GetShorty(&shorty_len);
  const int32_t num_params = static_cast<int32_t>(shorty_len) - 1;
  const bool is_static = method->IsStatic();
  const size_t first_arg_reg = accessor.RegistersSize() - accessor.InsSize();

  StackHandleScope<2> hs(self);
  ObjPtr<mirror::Class> obj_array_class = GetClassRoot<mirror::ObjectArray<mirror::Object>>();
  ObjPtr<mirror::ObjectArray<mirror::Object>> args_array =
      mirror::ObjectArray<mirror::Object>::Alloc(self, obj_array_class, num_params);
  if (UNLIKELY(args_array == nullptr)) {
    return true;  // OOM pending on self
  }
  Handle<mirror::ObjectArray<mirror::Object>> h_args(hs.NewHandle(args_array));

  size_t cur_reg = first_arg_reg + (is_static ? 0u : 1u);
  for (int32_t i = 0; i < num_params; ++i) {
    char c = shorty[i + 1];
    switch (c) {
      case 'L': {
        ObjPtr<mirror::Object> obj = shadow_frame.GetVRegReference(cur_reg);
        h_args->Set(i, obj);
        cur_reg++;
        break;
      }
      case 'J':
      case 'D': {
        JValue val;
        val.SetJ(shadow_frame.GetVRegLong(cur_reg));
        ObjPtr<mirror::Object> boxed = BoxPrimitive(Primitive::GetType(c), val);
        if (UNLIKELY(self->IsExceptionPending())) {
          return true;
        }
        h_args->Set(i, boxed);
        cur_reg += 2;
        break;
      }
      default: {
        JValue val;
        val.SetI(shadow_frame.GetVReg(cur_reg));
        ObjPtr<mirror::Object> boxed = BoxPrimitive(Primitive::GetType(c), val);
        if (UNLIKELY(self->IsExceptionPending())) {
          return true;
        }
        h_args->Set(i, boxed);
        cur_reg++;
        break;
      }
    }
  }

  // Read receiver after all allocations so GC-moved references stay fresh.
  Handle<mirror::Object> h_receiver(
      hs.NewHandle(is_static ? nullptr : shadow_frame.GetVRegReference(first_arg_reg)));

  uint32_t dispatch_args[4];
  {
    ScopedAssertNoThreadSuspension sants("RomHookBuildDispatchArgs");
    uint64_t raw_id = static_cast<uint64_t>(hook_id);
    dispatch_args[0] = static_cast<uint32_t>(raw_id & 0xffffffffu);
    dispatch_args[1] = static_cast<uint32_t>(raw_id >> 32);
    dispatch_args[2] = StackReference<mirror::Object>::FromMirrorPtr(h_receiver.Get()).AsVRegValue();
    dispatch_args[3] = StackReference<mirror::Object>::FromMirrorPtr(h_args.Get()).AsVRegValue();
  }

  JValue dispatch_result;
  dispatch_method->Invoke(self, dispatch_args, sizeof(dispatch_args), &dispatch_result, "LJLL");
  if (UNLIKELY(self->IsExceptionPending())) {
    result->SetJ(0);
    return true;
  }

  char ret_type = shorty[0];
  if (ret_type == 'V') {
    result->SetJ(0);
  } else if (ret_type == 'L') {
    result->SetL(dispatch_result.GetL());
  } else {
    ObjPtr<mirror::Object> ret_obj = dispatch_result.GetL();
    if (ret_obj == nullptr) {
      result->SetJ(0);
    } else {
      ObjPtr<mirror::Class> prim_class =
          Runtime::Current()->GetClassLinker()->FindPrimitiveClass(ret_type);
      if (!UnboxPrimitiveForResult(ret_obj, prim_class, result)) {
        result->SetJ(0);
      }
    }
  }
  return true;
}

jobject InvokeOriginal(const ScopedObjectAccessAlreadyRunnable& soa,
                       int64_t hook_id,
                       jobject java_receiver,
                       jobjectArray java_args) {
  ArtMethod* backup = nullptr;
  {
    ScopedAssertNoThreadSuspension sants("RomHookLookupBackup");
    std::shared_lock<std::shared_mutex> lock(g_hook_mutex);
    auto it = g_hooks_by_id.find(hook_id);
    if (it != g_hooks_by_id.end()) {
      backup = it->second.backup;
    }
  }
  if (backup == nullptr) {
    ThrowIllegalStateException("Original method not found for hook ID");
    return nullptr;
  }

  Thread* self = soa.Self();
  ClassLinker* class_linker = Runtime::Current()->GetClassLinker();
  uint32_t shorty_len = 0;
  const char* shorty = backup->GetShorty(&shorty_len);
  const int32_t num_params = static_cast<int32_t>(shorty_len) - 1;

  ObjPtr<mirror::Object> receiver =
      backup->IsStatic() ? nullptr : soa.Decode<mirror::Object>(java_receiver);
  if (!backup->IsStatic() && receiver == nullptr) {
    ThrowNullPointerException("Expected receiver for non-static original invocation");
    return nullptr;
  }

  ObjPtr<mirror::ObjectArray<mirror::Object>> args_array =
      soa.Decode<mirror::ObjectArray<mirror::Object>>(java_args);
  const int32_t provided_args = (args_array != nullptr) ? args_array->GetLength() : 0;

  std::vector<uint32_t> arg_slots;
  arg_slots.reserve(static_cast<size_t>(num_params) * 2 + 1);

  {
    if (!backup->IsStatic()) {
      arg_slots.push_back(
          StackReference<mirror::Object>::FromMirrorPtr(receiver.Ptr()).AsVRegValue());
    }
    for (int32_t i = 0; i < num_params; ++i) {
      char c = shorty[i + 1];
      ObjPtr<mirror::Object> arg_obj =
          (i < provided_args) ? args_array->Get(i) : nullptr;
      if (c == 'L') {
        arg_slots.push_back(
            StackReference<mirror::Object>::FromMirrorPtr(arg_obj.Ptr()).AsVRegValue());
      } else {
        JValue unboxed;
        if (arg_obj == nullptr) {
          unboxed.SetJ(0);
        } else {
          ObjPtr<mirror::Class> prim_class = class_linker->FindPrimitiveClass(c);
          if (!UnboxPrimitiveForResult(arg_obj, prim_class, &unboxed)) {
            return nullptr;
          }
        }
        if (c == 'J' || c == 'D') {
          uint64_t wide = static_cast<uint64_t>(unboxed.GetJ());
          arg_slots.push_back(static_cast<uint32_t>(wide & 0xffffffffu));
          arg_slots.push_back(static_cast<uint32_t>(wide >> 32));
        } else {
          arg_slots.push_back(static_cast<uint32_t>(unboxed.GetI()));
        }
      }
    }
  }

  JValue result;
  backup->Invoke(self,
                 arg_slots.empty() ? nullptr : arg_slots.data(),
                 static_cast<uint32_t>(arg_slots.size() * sizeof(uint32_t)),
                 &result,
                 shorty);
  if (self->IsExceptionPending()) {
    return nullptr;
  }

  char ret_type = shorty[0];
  if (ret_type == 'V') {
    return nullptr;
  }
  if (ret_type == 'L') {
    return soa.AddLocalReference<jobject>(result.GetL());
  }
  ObjPtr<mirror::Object> boxed = BoxPrimitive(Primitive::GetType(ret_type), result);
  if (self->IsExceptionPending()) {
    return nullptr;
  }
  return soa.AddLocalReference<jobject>(boxed);
}

}  // namespace rom_hook
}  // namespace art
