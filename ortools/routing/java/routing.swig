// Copyright 2010-2025 Google LLC
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// TODO(user): Refactor this file to adhere to the SWIG style guide.
//swiglint: disable full-signature

%module Globals

%include "std_pair.i"
%template(IntBoolPair) std::pair<int, bool>;

%include "ortools/util/java/vector.swig"
%include "ortools/util/java/proto.i"
%import "ortools/constraint_solver/java/constraint_solver.swig"
%import "ortools/util/java/sorted_interval_list.swig" // Domain

%include "ortools/routing/java/index_manager.swig"

// We need to forward-declare the protos here, so that PROTO_INPUT involving it
// works correctly. The order matters very much: this declaration needs to be
// before the %{ #include ".../routing.h" %}.
namespace operations_research {
// constraint_solver/search_stats.proto
class SubSolverStatistics;
}  // namespace operations_research
namespace operations_research::routing {
// enum.proto
struct FirstSolutionStrategy;
struct LocalSearchMetaheuristic;
struct RoutingSearchStatus;
// ils.proto
class IteratedLocalSearchParameters;
// parameters.proto
class RoutingModelParameters;
class RoutingSearchParameters;
}  // namespace operations_research::routing

// Include the files we want to wrap a first time.
%{
#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "absl/time/time.h"
#include "ortools/constraint_solver/search_stats.pb.h"
#include "ortools/routing/enums.pb.h"
#include "ortools/routing/ils.pb.h"
#include "ortools/routing/types.h"
#include "ortools/routing/index_manager.h"
#include "ortools/routing/parameters.pb.h"
#include "ortools/routing/parameters.h"
#include "ortools/routing/routing.h"
#include "ortools/util/optional_boolean.pb.h"

namespace {

class RoutingNullPointerError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

class RoutingIllegalStateError : public std::logic_error {
 public:
  using std::logic_error::logic_error;
};

void ThrowJavaIllegalStateException(JNIEnv* jenv, const char* msg) {
  jenv->ExceptionClear();
  jclass excep = jenv->FindClass("java/lang/IllegalStateException");
  if (excep != nullptr) {
    jenv->ThrowNew(excep, msg);
    jenv->DeleteLocalRef(excep);
  }
}

void CheckModelClosed(const operations_research::routing::Model& model,
                      const char* method_name) {
  if (model.CostVar() == nullptr) {
    throw RoutingIllegalStateError(
        std::string("model must be closed before calling ") + method_name);
  }
}

void CheckVehicleIndex(const operations_research::routing::Model& model,
                       int vehicle) {
  if (vehicle < 0 || vehicle >= model.vehicles()) {
    throw std::out_of_range("vehicle index out of range");
  }
}

}  // namespace

class RAIIExceptionChecker {
  public:
    RAIIExceptionChecker(JNIEnv* jenv) : jenv_(jenv) {}
    ~RAIIExceptionChecker() { assert(jenv_->ExceptionCheck() == 0); }
  private:
    JNIEnv* const jenv_;
};
%}

// Custom typemaps for types not covered by google.swig / util/java/vector.swig.
// Output typemaps for std::vector<std::vector<CType>> as JavaType[][].
%define MATRIX_OUT_AS_JAVA_ARRAY(CType, JavaType, JavaTypeName, JniDescriptor)
%typemap(javaout) std::vector<std::vector<CType>> {
  return $jnicall;
}
%typemap(out) std::vector<std::vector<CType>> %{
  const std::vector<std::vector<CType>>& mat = $1;
  jclass inner_class = jenv->FindClass(JniDescriptor);
  if (inner_class == nullptr) return $null;
  $result = jenv->NewObjectArray(static_cast<jsize>(mat.size()), inner_class, nullptr);
  if ($result == nullptr) {
    jenv->DeleteLocalRef(inner_class);
    return $null;
  }
  for (size_t i = 0; i < mat.size(); ++i) {
    const jsize inner_size = static_cast<jsize>(mat[i].size());
    j ## JavaType ## Array inner_array = jenv->New ## JavaTypeName ## Array(inner_size);
    if (inner_array == nullptr) {
      jenv->DeleteLocalRef(inner_class);
      return $null;
    }
    if (inner_size > 0) {
      jenv->Set ## JavaTypeName ## ArrayRegion(
          inner_array, 0, inner_size,
          reinterpret_cast<const j ## JavaType*>(mat[i].data()));
    }
    jenv->SetObjectArrayElement($result, static_cast<jsize>(i), inner_array);
    jenv->DeleteLocalRef(inner_array);
  }
  jenv->DeleteLocalRef(inner_class);
%}
%enddef  // MATRIX_OUT_AS_JAVA_ARRAY

MATRIX_OUT_AS_JAVA_ARRAY(int, int, Int, "[I");
MATRIX_OUT_AS_JAVA_ARRAY(int64_t, long, Long, "[J");

// Output typemaps for vectors of non-owned object pointers as JavaType[].
// JavaType is the Java type name (e.g. Dimension or Model.ResourceGroup) and
// JniClassName is its JNI binary class name inside JavaPackage (e.g. Dimension
// or Model$ResourceGroup).
%define VECTOR_POINTER_OUT(CType, JavaType, JniClassName, JavaPackage)
%typemap(jstype) const std::vector<CType*>& "JavaType[]"
%typemap(jtype) const std::vector<CType*>& "JavaType[]"
%typemap(jni) const std::vector<CType*>& "jobjectArray"
%typemap(javaout) const std::vector<CType*>& {
  return $jnicall;
}
%typemap(out) const std::vector<CType*>& %{
  if ($1 == nullptr) return $null;
  jclass object_class = jenv->FindClass(#JavaPackage "/" JniClassName);
  if (object_class == nullptr) return $null;
  jmethodID ctor = jenv->GetMethodID(object_class, "<init>", "(JZ)V");
  if (ctor == nullptr) {
    jenv->DeleteLocalRef(object_class);
    return $null;
  }
  $result = jenv->NewObjectArray(static_cast<jsize>($1->size()), object_class, nullptr);
  if ($result == nullptr) {
    jenv->DeleteLocalRef(object_class);
    return $null;
  }
  for (size_t i = 0; i < $1->size(); ++i) {
    if ((*$1)[i] == nullptr) {
      jenv->SetObjectArrayElement($result, static_cast<jsize>(i), nullptr);
      continue;
    }
    jlong obj_ptr = 0;
    *reinterpret_cast<CType**>(&obj_ptr) = (*$1)[i];
    jobject elem = jenv->NewObject(object_class, ctor, obj_ptr, JNI_FALSE);
    if (elem == nullptr) {
      jenv->DeleteLocalRef(object_class);
      return $null;
    }
    jenv->SetObjectArrayElement($result, static_cast<jsize>(i), elem);
    jenv->DeleteLocalRef(elem);
  }
  jenv->DeleteLocalRef(object_class);
%}

%typemap(jstype) std::vector<CType*> "JavaType[]"
%typemap(jtype) std::vector<CType*> "JavaType[]"
%typemap(jni) std::vector<CType*> "jobjectArray"
%typemap(javaout) std::vector<CType*> {
  return $jnicall;
}
%typemap(out) std::vector<CType*> %{
  const std::vector<CType*>& vec = $1;
  jclass object_class = jenv->FindClass(#JavaPackage "/" JniClassName);
  if (object_class == nullptr) return $null;
  jmethodID ctor = jenv->GetMethodID(object_class, "<init>", "(JZ)V");
  if (ctor == nullptr) {
    jenv->DeleteLocalRef(object_class);
    return $null;
  }
  $result = jenv->NewObjectArray(static_cast<jsize>(vec.size()), object_class, nullptr);
  if ($result == nullptr) {
    jenv->DeleteLocalRef(object_class);
    return $null;
  }
  for (size_t i = 0; i < vec.size(); ++i) {
    if (vec[i] == nullptr) {
      jenv->SetObjectArrayElement($result, static_cast<jsize>(i), nullptr);
      continue;
    }
    jlong obj_ptr = 0;
    *reinterpret_cast<CType**>(&obj_ptr) = vec[i];
    jobject elem = jenv->NewObject(object_class, ctor, obj_ptr, JNI_FALSE);
    if (elem == nullptr) {
      jenv->DeleteLocalRef(object_class);
      return $null;
    }
    jenv->SetObjectArrayElement($result, static_cast<jsize>(i), elem);
    jenv->DeleteLocalRef(elem);
  }
  jenv->DeleteLocalRef(object_class);
%}
%enddef  // VECTOR_POINTER_OUT

%define VECTOR_CONST_POINTER_OUT(CType, JavaType, JniClassName, JavaPackage)
%typemap(jstype) std::vector<const CType*> "JavaType[]"
%typemap(jtype) std::vector<const CType*> "JavaType[]"
%typemap(jni) std::vector<const CType*> "jobjectArray"
%typemap(javaout) std::vector<const CType*> {
  return $jnicall;
}
%typemap(out) std::vector<const CType*> %{
  const std::vector<const CType*>& vec = $1;
  jclass object_class = jenv->FindClass(#JavaPackage "/" JniClassName);
  if (object_class == nullptr) return $null;
  jmethodID ctor = jenv->GetMethodID(object_class, "<init>", "(JZ)V");
  if (ctor == nullptr) {
    jenv->DeleteLocalRef(object_class);
    return $null;
  }
  $result = jenv->NewObjectArray(static_cast<jsize>(vec.size()), object_class, nullptr);
  if ($result == nullptr) {
    jenv->DeleteLocalRef(object_class);
    return $null;
  }
  for (size_t i = 0; i < vec.size(); ++i) {
    if (vec[i] == nullptr) {
      jenv->SetObjectArrayElement($result, static_cast<jsize>(i), nullptr);
      continue;
    }
    jlong obj_ptr = 0;
    *reinterpret_cast<const CType**>(&obj_ptr) = vec[i];
    jobject elem = jenv->NewObject(object_class, ctor, obj_ptr, JNI_FALSE);
    if (elem == nullptr) {
      jenv->DeleteLocalRef(object_class);
      return $null;
    }
    jenv->SetObjectArrayElement($result, static_cast<jsize>(i), elem);
    jenv->DeleteLocalRef(elem);
  }
  jenv->DeleteLocalRef(object_class);
%}
%enddef  // VECTOR_CONST_POINTER_OUT

VECTOR_POINTER_OUT(operations_research::routing::Dimension, Dimension, "Dimension",
                   com/google/ortools/routing);
VECTOR_CONST_POINTER_OUT(operations_research::routing::Dimension, Dimension, "Dimension",
                         com/google/ortools/routing);
VECTOR_POINTER_OUT(operations_research::routing::Model::ResourceGroup, Model.ResourceGroup,
                   "Model$ResourceGroup",
                   com/google/ortools/routing);

// Input typemap for const std::vector<const operations_research::Assignment*>&
%typemap(jstype) const std::vector<const operations_research::Assignment*>& "Assignment[]"
%typemap(javain) const std::vector<const operations_research::Assignment*>& "$javainput"
%typemap(jtype) const std::vector<const operations_research::Assignment*>& "Assignment[]"
%typemap(jni) const std::vector<const operations_research::Assignment*>& "jobjectArray"
%typemap(in) const std::vector<const operations_research::Assignment*>& (
    std::vector<const operations_research::Assignment*> result) %{
  if ($input == nullptr) {
    SWIG_JavaThrowException(jenv, SWIG_JavaNullPointerException, "null assignments array");
    return $null;
  }
  jclass object_class = jenv->FindClass(
      "com/google/ortools/constraintsolver/Assignment");
  if (object_class == nullptr) return $null;
  jmethodID method_id = jenv->GetStaticMethodID(
      object_class, "getCPtr",
      "(Lcom/google/ortools/constraintsolver/Assignment;)J");
  if (method_id == nullptr) {
    jenv->DeleteLocalRef(object_class);
    return $null;
  }
  const jsize size = jenv->GetArrayLength($input);
  result.reserve(size);
  for (jsize i = 0; i < size; ++i) {
    jobject elem = jenv->GetObjectArrayElement($input, i);
    jlong ptr_value = jenv->CallStaticLongMethod(object_class, method_id, elem);
    jenv->DeleteLocalRef(elem);
    if (jenv->ExceptionCheck()) {
      jenv->DeleteLocalRef(object_class);
      return $null;
    }
    result.push_back(reinterpret_cast<const operations_research::Assignment*>(ptr_value));
  }
  jenv->DeleteLocalRef(object_class);
  $1 = &result;
%}

// Map absl::Duration <-> java.time.Duration.
%typemap(jni) absl::Duration "jobject"
%typemap(jtype) absl::Duration "java.time.Duration"
%typemap(jstype) absl::Duration "java.time.Duration"
%typemap(javain) absl::Duration "$javainput"
%typemap(javaout) absl::Duration {
  return $jnicall;
}
%typemap(in) absl::Duration %{
  if ($input == nullptr) {
    SWIG_JavaThrowException(jenv, SWIG_JavaNullPointerException, "null duration");
    return $null;
  }
  jclass $input_cls = jenv->FindClass("java/time/Duration");
  if ($input_cls == nullptr) return $null;
  jmethodID $input_get_seconds = jenv->GetMethodID($input_cls, "getSeconds", "()J");
  jmethodID $input_get_nano = jenv->GetMethodID($input_cls, "getNano", "()I");
  jenv->DeleteLocalRef($input_cls);
  if ($input_get_seconds == nullptr || $input_get_nano == nullptr) return $null;
  const int64_t $input_sec = jenv->CallLongMethod($input, $input_get_seconds);
  if (jenv->ExceptionCheck()) return $null;
  const int32_t $input_nano = jenv->CallIntMethod($input, $input_get_nano);
  if (jenv->ExceptionCheck()) return $null;
  if ($input_sec == std::numeric_limits<int64_t>::max()) {
    $1 = absl::InfiniteDuration();
  } else if ($input_sec == std::numeric_limits<int64_t>::min()) {
    $1 = -absl::InfiniteDuration();
  } else {
    $1 = absl::Seconds($input_sec) + absl::Nanoseconds($input_nano);
  }
%}
%typemap(out) absl::Duration %{
  const absl::Duration $result_dur = $1;
  jclass $result_cls = jenv->FindClass("java/time/Duration");
  if ($result_cls == nullptr) return $null;
  jmethodID $result_of_seconds = jenv->GetStaticMethodID(
      $result_cls, "ofSeconds", "(JJ)Ljava/time/Duration;");
  if ($result_of_seconds == nullptr) {
    jenv->DeleteLocalRef($result_cls);
    return $null;
  }
  int64_t $result_sec = 0;
  int64_t $result_nano = 0;
  if ($result_dur == absl::InfiniteDuration()) {
    $result_sec = std::numeric_limits<int64_t>::max();
    $result_nano = 999999999;
  } else if ($result_dur == -absl::InfiniteDuration()) {
    $result_sec = std::numeric_limits<int64_t>::min();
    $result_nano = 0;
  } else {
    absl::Duration $result_rem;
    $result_sec = absl::IDivDuration($result_dur, absl::Seconds(1), &$result_rem);
    $result_nano = absl::ToInt64Nanoseconds($result_rem);
    if ($result_nano < 0) {
      $result_sec -= 1;
      $result_nano += 1000000000LL;
    }
  }
  $result = jenv->CallStaticObjectMethod(
      $result_cls, $result_of_seconds,
      static_cast<jlong>($result_sec), static_cast<jlong>($result_nano));
  jenv->DeleteLocalRef($result_cls);
%}

// Map std::optional<int64_t> -> boxed java.lang.Long (null for std::nullopt).
%typemap(jni) std::optional<int64_t> "jobject"
%typemap(jtype) std::optional<int64_t> "Long"
%typemap(jstype) std::optional<int64_t> "Long"
%typemap(javaout) std::optional<int64_t> {
  return $jnicall;
}
%typemap(out) std::optional<int64_t> %{
  const std::optional<int64_t> opt = $1;
  if (!opt.has_value()) {
    $result = nullptr;
  } else {
    jclass long_class = jenv->FindClass("java/lang/Long");
    if (long_class == nullptr) return $null;
    jmethodID value_of = jenv->GetStaticMethodID(long_class, "valueOf", "(J)Ljava/lang/Long;");
    if (value_of == nullptr) {
      jenv->DeleteLocalRef(long_class);
      return $null;
    }
    $result = jenv->CallStaticObjectMethod(
        long_class, value_of, static_cast<jlong>(opt.value()));
    jenv->DeleteLocalRef(long_class);
  }
%}

// Map route evaluator callback to java.util.function.Function<long[], Long>.
%typemap(jni) std::function<std::optional<int64_t>(const std::vector<int64_t>&)> "jobject"
%typemap(jtype) std::function<std::optional<int64_t>(const std::vector<int64_t>&)> "Function<long[], Long>"
%typemap(jstype) std::function<std::optional<int64_t>(const std::vector<int64_t>&)> "Function<long[], Long>"
%typemap(javain) std::function<std::optional<int64_t>(const std::vector<int64_t>&)> "$javainput"
%typemap(in) std::function<std::optional<int64_t>(const std::vector<int64_t>&)> %{
  if ($input == nullptr) {
    SWIG_JavaThrowException(jenv, SWIG_JavaNullPointerException, "null route evaluator");
    return $null;
  }
  jclass $input_object_class = jenv->GetObjectClass($input);
  if ($input_object_class == nullptr || jenv->ExceptionCheck()) return $null;
  jmethodID $input_method_id = jenv->GetMethodID(
      $input_object_class, "apply", "(Ljava/lang/Object;)Ljava/lang/Object;");
  jenv->DeleteLocalRef($input_object_class);
  if ($input_method_id == nullptr || jenv->ExceptionCheck()) return $null;
  jclass $input_long_class = jenv->FindClass("java/lang/Long");
  if ($input_long_class == nullptr || jenv->ExceptionCheck()) return $null;
  jmethodID $input_long_value_id =
      jenv->GetMethodID($input_long_class, "longValue", "()J");
  jenv->DeleteLocalRef($input_long_class);
  if ($input_long_value_id == nullptr || jenv->ExceptionCheck()) return $null;
  JavaVM* $input_jvm = nullptr;
  if (jenv->GetJavaVM(&$input_jvm) != JNI_OK || $input_jvm == nullptr) {
    SWIG_JavaThrowException(jenv, SWIG_JavaRuntimeException,
                            "failed to get JavaVM");
    return $null;
  }
  jobject $input_object = jenv->NewGlobalRef($input);
  if ($input_object == nullptr || jenv->ExceptionCheck()) {
    if ($input_object != nullptr) {
      jenv->DeleteGlobalRef($input_object);
    }
    if (!jenv->ExceptionCheck()) {
      SWIG_JavaThrowException(
          jenv, SWIG_JavaOutOfMemoryError,
          "failed to create global ref for route evaluator");
    }
    return $null;
  }
  auto $input_guard = std::make_shared<GlobalRefGuard>($input_jvm, $input_object);
  $1 = [$input_jvm, $input_object, $input_method_id, $input_long_value_id,
        $input_guard](const std::vector<int64_t>& route) -> std::optional<int64_t> {
    if (route.size() > static_cast<size_t>(std::numeric_limits<jsize>::max())) {
      return std::nullopt;
    }
    JNIEnv* env = nullptr;
    bool attached = false;
    jint env_status = $input_jvm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (env_status == JNI_EDETACHED) {
      if ($input_jvm->AttachCurrentThread(reinterpret_cast<void**>(&env), nullptr) != JNI_OK ||
          env == nullptr) {
        return std::nullopt;
      }
      attached = true;
    } else if (env_status != JNI_OK || env == nullptr) {
      return std::nullopt;
    }
    if (env->ExceptionCheck()) {
      if (attached) $input_jvm->DetachCurrentThread();
      return std::nullopt;
    }
    jlongArray jroute = env->NewLongArray(static_cast<jsize>(route.size()));
    if (jroute == nullptr || env->ExceptionCheck()) {
      if (jroute != nullptr) env->DeleteLocalRef(jroute);
      env->ExceptionClear();
      if (attached) $input_jvm->DetachCurrentThread();
      return std::nullopt;
    }
    if (!route.empty()) {
      env->SetLongArrayRegion(jroute, 0, static_cast<jsize>(route.size()),
                              reinterpret_cast<const jlong*>(route.data()));
      if (env->ExceptionCheck()) {
        env->DeleteLocalRef(jroute);
        env->ExceptionClear();
        if (attached) $input_jvm->DetachCurrentThread();
        return std::nullopt;
      }
    }
    jobject jres = env->CallObjectMethod($input_object, $input_method_id, jroute);
    env->DeleteLocalRef(jroute);
    if (env->ExceptionCheck()) {
      if (jres != nullptr) env->DeleteLocalRef(jres);
      env->ExceptionClear();
      if (attached) $input_jvm->DetachCurrentThread();
      return std::nullopt;
    }
    std::optional<int64_t> result = std::nullopt;
    if (jres != nullptr) {
      const jlong val = env->CallLongMethod(jres, $input_long_value_id);
      env->DeleteLocalRef(jres);
      if (env->ExceptionCheck()) {
        env->ExceptionClear();
        if (attached) $input_jvm->DetachCurrentThread();
        return std::nullopt;
      }
      result = static_cast<int64_t>(val);
    }
    if (attached) {
      $input_jvm->DetachCurrentThread();
    }
    return result;
  };
%}

// Guard Java callback arguments that use constraint_solver.swig typemaps
// without a null check before jenv->GetObjectClass($input).
%typemap(javain) std::function<int64_t(int64_t)> initializer
    "java.util.Objects.requireNonNull($javainput, \"initializer must not be null\")"
%typemap(javain) std::function<bool(int64_t)> is_match
    "java.util.Objects.requireNonNull($javainput, \"is_match must not be null\")"

// Add needed import to GlobalsJNI.java
%pragma(java) jniclassimports=%{
// Types from ConstraintSolver
import com.google.ortools.constraintsolver.Assignment;
import com.google.ortools.constraintsolver.IntVar;
import com.google.ortools.constraintsolver.IntervalVar;
import com.google.ortools.constraintsolver.LocalSearchFilter;
import com.google.ortools.constraintsolver.LocalSearchOperator;
import com.google.ortools.constraintsolver.SearchMonitor;

// Used to wrap Domain
import com.google.ortools.util.Domain;

// Used to wrap std::function<std::string()>
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/Supplier.html
import java.util.function.Supplier;

// Used to wrap std::function<bool()>
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/BooleanSupplier.html
import java.util.function.BooleanSupplier;

// Used to wrap std::function<int(int64_t)>
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/LongToIntFunction.html
import java.util.function.LongToIntFunction;

// Used to wrap std::function<int64_t(int64_t)>
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/LongUnaryOperator.html
import java.util.function.LongUnaryOperator;

// Used to wrap std::function<int64_t(int64_t, int64_t)>
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/LongBinaryOperator.html
import java.util.function.LongBinaryOperator;

// Used to wrap std::function<int64_t(int64_t, int64_t, int64_t)>
// note: Java does not provide TernaryOperator so we provide it
import com.google.ortools.constraintsolver.LongTernaryOperator;

// Used to wrap std::function<int64_t(int, int)>
// note: Java does not provide it, so we provide it.
import com.google.ortools.constraintsolver.IntIntToLongFunction;

// Used to wrap std::function<bool(int64_t)>
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/LongPredicate.html
import java.util.function.LongPredicate;

// Used to wrap std::function<bool(int64_t, int64_t, int64_t)>
// note: Java does not provide TernaryPredicate so we provide it
import com.google.ortools.constraintsolver.LongTernaryPredicate;

// Used to wrap std::function<void(Solver*)>
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/Consumer.html
import java.util.function.Consumer;

// Used to wrap std::function<std::optional<int64_t>(const std::vector<int64_t>&)>
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/Function.html
import java.util.function.Function;

// Used to wrap std::function<void(int64_t)>
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/LongConsumer.html
import java.util.function.LongConsumer;

// Used to wrap std::function<void()>
// see https://docs.oracle.com/javase/8/docs/api/java/lang/Runnable.html
import java.lang.Runnable;
%}

// Protobuf support
PROTO_INPUT(operations_research::routing::IteratedLocalSearchParameters,
            com.google.ortools.routing.IteratedLocalSearchParameters,
            ils)
PROTO_INPUT(operations_research::routing::RoutingModelParameters,
            com.google.ortools.routing.RoutingModelParameters,
            parameters)
PROTO_INPUT(operations_research::routing::RoutingSearchParameters,
            com.google.ortools.routing.RoutingSearchParameters,
            search_parameters)
PROTO_INPUT(operations_research::routing::RoutingSearchParameters,
            com.google.ortools.routing.RoutingSearchParameters,
            parameters)
PROTO2_RETURN(operations_research::routing::IteratedLocalSearchParameters,
              com.google.ortools.routing.IteratedLocalSearchParameters)
PROTO2_RETURN(operations_research::routing::RoutingModelParameters,
              com.google.ortools.routing.RoutingModelParameters)
PROTO2_RETURN(operations_research::routing::RoutingSearchParameters,
              com.google.ortools.routing.RoutingSearchParameters)
PROTO2_RETURN(operations_research::SubSolverStatistics,
              com.google.ortools.constraintsolver.SubSolverStatistics)
PROTO_ENUM_RETURN(operations_research::routing::FirstSolutionStrategy::Value,
                  com.google.ortools.routing.FirstSolutionStrategy.Value)
PROTO_ENUM_RETURN(operations_research::routing::RoutingSearchStatus::Value,
                  com.google.ortools.routing.RoutingSearchStatus.Value)

// Add needed import to Globals.java
%pragma(java) moduleimports=%{
// Types from ConstraintSolver
import com.google.ortools.constraintsolver.Assignment;
import com.google.ortools.constraintsolver.IntVar;
%}

// Wrap parameters.h according to the SWIG style guide.
%ignoreall
%unignore operations_research::routing;
namespace operations_research::routing {
// parameters.h
// NOTE(user): These functions are global, so in Java, they are in the
// Globals.java file. (import com.[...].routing.Globals).
%rename (defaultRoutingSearchParameters) DefaultRoutingSearchParameters;
%rename (defaultRoutingModelParameters) DefaultRoutingModelParameters;
%rename (defaultSecondaryRoutingSearchParameters) DefaultSecondaryRoutingSearchParameters;
%rename (recommendedIteratedLocalSearchParameters) RecommendedIteratedLocalSearchParameters;
%rename (findErrorInRoutingSearchParameters) FindErrorInRoutingSearchParameters;
%rename (findErrorsInRoutingSearchParameters) FindErrorsInRoutingSearchParameters;
%rename (findErrorsInIteratedLocalSearchParameters) FindErrorsInIteratedLocalSearchParameters;
}  // namespace operations_research::routing

%include "ortools/routing/parameters.h"
%unignoreall

// Routing
// Wrap routing.h according to the SWIG style guide.
%exception {
  try {
    $action
  } catch (const RoutingNullPointerError& e) {
    SWIG_JavaThrowException(jenv, SWIG_JavaNullPointerException, e.what());
    return $null;
  } catch (const RoutingIllegalStateError& e) {
    ThrowJavaIllegalStateException(jenv, e.what());
    return $null;
  } catch (const std::out_of_range& e) {
    SWIG_JavaThrowException(jenv, SWIG_JavaIndexOutOfBoundsException, e.what());
    return $null;
  } catch (const std::invalid_argument& e) {
    SWIG_JavaThrowException(jenv, SWIG_JavaIllegalArgumentException, e.what());
    return $null;
  } catch (const std::exception& e) {
    SWIG_JavaThrowException(jenv, SWIG_JavaRuntimeException, e.what());
    return $null;
  }
}

%typemap(check) const operations_research::routing::Model* routing_model {
  if ($1 == nullptr) {
    SWIG_JavaThrowException(jenv, SWIG_JavaNullPointerException,
                            "routing_model must not be null");
    return $null;
  }
}
%typemap(check) int num_bounds {
  if ($1 < 0) {
    SWIG_JavaThrowException(jenv, SWIG_JavaIllegalArgumentException,
                            "num_bounds must be non-negative");
    return $null;
  }
}

%ignoreall
%unignore operations_research::routing;
namespace operations_research::routing {

// PathsMetadata
%unignore PathsMetadata;
%unignore PathsMetadata::PathsMetadata;
%ignore PathsMetadata::IsStart;
%ignore PathsMetadata::IsEnd;
%ignore PathsMetadata::GetPath;
%ignore PathsMetadata::Start;
%ignore PathsMetadata::End;
%unignore PathsMetadata::isStart;
%unignore PathsMetadata::isEnd;
%unignore PathsMetadata::getPath;
%unignore PathsMetadata::start;
%unignore PathsMetadata::end;
%rename (numPaths) PathsMetadata::NumPaths;
%rename (paths) PathsMetadata::Paths;
%rename (starts) PathsMetadata::Starts;
%rename (ends) PathsMetadata::Ends;
%extend PathsMetadata {
  bool isStart(int64_t node) const {
    if (node < 0 || node >= static_cast<int64_t>($self->Paths().size())) {
      throw std::out_of_range("node index out of range");
    }
    return $self->IsStart(node);
  }
  bool isEnd(int64_t node) const {
    if (node < 0 || node >= static_cast<int64_t>($self->Paths().size())) {
      throw std::out_of_range("node index out of range");
    }
    return $self->IsEnd(node);
  }
  int getPath(int64_t start_or_end_node) const {
    if (start_or_end_node < 0 ||
        start_or_end_node >= static_cast<int64_t>($self->Paths().size())) {
      throw std::out_of_range("node index out of range");
    }
    return $self->GetPath(start_or_end_node);
  }
  int64_t start(int path) const {
    if (path < 0 || path >= $self->NumPaths()) {
      throw std::out_of_range("path index out of range");
    }
    return $self->Start(path);
  }
  int64_t end(int path) const {
    if (path < 0 || path >= $self->NumPaths()) {
      throw std::out_of_range("path index out of range");
    }
    return $self->End(path);
  }
}

// SearchStats
%unignore SearchStats;
%unignore SearchStats::SearchStats;
%rename (numCpSatCallsInLpScheduling) SearchStats::num_cp_sat_calls_in_lp_scheduling;
%rename (numCpSatCacheHitsInLpScheduling) SearchStats::num_cp_sat_cache_hits_in_lp_scheduling;
%rename (numGlopCallsInLpScheduling) SearchStats::num_glop_calls_in_lp_scheduling;
%rename (numMinCostFlowCalls) SearchStats::num_min_cost_flow_calls;
%rename (numCpSatCallsInRouting) SearchStats::num_cp_sat_calls_in_routing;
%rename (numGeneralizedCpSatCallsInRouting) SearchStats::num_generalized_cp_sat_calls_in_routing;

// GlobalVehicleBreaksConstraint
%typemap(javaimports) GlobalVehicleBreaksConstraint %{
// Types from ConstraintSolver
import com.google.ortools.constraintsolver.Constraint;
%}

// Nested classes of Model
%unignore Model::VehicleTypeContainer;
%rename (numTypes) Model::VehicleTypeContainer::NumTypes;
%ignore Model::VehicleTypeContainer::Type;
%unignore Model::VehicleTypeContainer::type;
%rename (typeIndexOfVehicle) Model::VehicleTypeContainer::type_index_of_vehicle;
%unignore Model::VehicleTypeContainer::getVehiclesPerVehicleClass;
%extend Model::VehicleTypeContainer {
  int type(int vehicle) const {
    if (vehicle < 0 ||
        vehicle >= static_cast<int>($self->type_index_of_vehicle.size())) {
      throw std::out_of_range("vehicle index out of range");
    }
    return $self->Type(vehicle);
  }
  std::vector<std::vector<int>> getVehiclesPerVehicleClass() const {
    std::vector<std::vector<int>> result;
    result.reserve($self->vehicles_per_vehicle_class.size());
    for (const std::deque<int>& vehicles : $self->vehicles_per_vehicle_class) {
      result.emplace_back(vehicles.begin(), vehicles.end());
    }
    return result;
  }
}

%unignore Model::ResourceGroup;
%rename (addResource) Model::ResourceGroup::AddResource;
%rename (notifyVehicleRequiresAResource) Model::ResourceGroup::NotifyVehicleRequiresAResource;
%rename (getVehiclesRequiringAResource) Model::ResourceGroup::GetVehiclesRequiringAResource;
%rename (vehicleRequiresAResource) Model::ResourceGroup::VehicleRequiresAResource;
%rename (setAllowedResourcesForVehicle) Model::ResourceGroup::SetAllowedResourcesForVehicle;
%rename (clearAllowedResourcesForVehicle) Model::ResourceGroup::ClearAllowedResourcesForVehicle;
%rename (isResourceAllowedForVehicle) Model::ResourceGroup::IsResourceAllowedForVehicle;
%rename (size) Model::ResourceGroup::Size;
%rename (index) Model::ResourceGroup::Index;

%unignore Model::ResourceGroup::Attributes;
%unignore Model::ResourceGroup::Attributes::Attributes;
%typemap(javaimports) Model::ResourceGroup::Attributes %{
import com.google.ortools.util.Domain;
%}
%rename (startDomain) Model::ResourceGroup::Attributes::start_domain;
%rename (endDomain) Model::ResourceGroup::Attributes::end_domain;
%rename (spanUpperBound) Model::ResourceGroup::Attributes::span_upper_bound;
%rename (fixedCost) Model::ResourceGroup::Attributes::fixed_cost;

%unignore Model::PickupDeliveryPosition;
%rename (pdPairIndex) Model::PickupDeliveryPosition::pd_pair_index;
%rename (alternativeIndex) Model::PickupDeliveryPosition::alternative_index;

%unignore Model::NodeNeighborsParameters;
%unignore Model::NodeNeighborsParameters::NodeNeighborsParameters;
%rename (numNeighbors) Model::NodeNeighborsParameters::num_neighbors;
%rename (addVehicleStartsToNeighbors) Model::NodeNeighborsParameters::add_vehicle_starts_to_neighbors;
%rename (addVehicleEndsToNeighbors) Model::NodeNeighborsParameters::add_vehicle_ends_to_neighbors;
%rename (onlySortNeighborsForPartialNeighborhoods) Model::NodeNeighborsParameters::only_sort_neighbors_for_partial_neighborhoods;
%extend Model::NodeNeighborsParameters {
  NodeNeighborsParameters() {
    return new operations_research::routing::Model::NodeNeighborsParameters();
  }
  NodeNeighborsParameters(
      int num_neighbors, bool add_vehicle_starts_to_neighbors = true,
      bool add_vehicle_ends_to_neighbors = false,
      bool only_sort_neighbors_for_partial_neighborhoods = true) {
    if (num_neighbors < 0) {
      throw std::invalid_argument("num_neighbors must be non-negative");
    }
    return new operations_research::routing::Model::NodeNeighborsParameters{
        num_neighbors, add_vehicle_starts_to_neighbors,
        add_vehicle_ends_to_neighbors,
        only_sort_neighbors_for_partial_neighborhoods};
  }
}

%unignore Model::NodeNeighborsByCostClass;
%unignore Model::NodeNeighborsByCostClass::NodeNeighborsByCostClass;
%typemap(javaconstruct) operations_research::routing::Model::NodeNeighborsByCostClass {
  this($imcall, true);
  this.routingModelRef = routing_model;
  this.computed = false;
  this.cached = false;
}
%typemap(javaout) const operations_research::routing::Model::NodeNeighborsByCostClass* {
  long cPtr = $jnicall;
  if (cPtr == 0) return null;
  Model.NodeNeighborsByCostClass result = new Model.NodeNeighborsByCostClass(cPtr, false);
  result.initCached(this);
  return result;
}
%javamethodmodifiers Model::NodeNeighborsByCostClass::ComputeNeighbors "private";
%javamethodmodifiers Model::NodeNeighborsByCostClass::GetIncomingNeighborsOfNodeForCostClass "private";
%javamethodmodifiers Model::NodeNeighborsByCostClass::GetOutgoingNeighborsOfNodeForCostClass "private";
%javamethodmodifiers Model::NodeNeighborsByCostClass::IsNeighborhoodArcForCostClass "private";
%rename (computeNeighborsNative) Model::NodeNeighborsByCostClass::ComputeNeighbors;
%rename (getIncomingNeighborsOfNodeForCostClassNative) Model::NodeNeighborsByCostClass::GetIncomingNeighborsOfNodeForCostClass;
%rename (getOutgoingNeighborsOfNodeForCostClassNative) Model::NodeNeighborsByCostClass::GetOutgoingNeighborsOfNodeForCostClass;
%rename (isNeighborhoodArcForCostClassNative) Model::NodeNeighborsByCostClass::IsNeighborhoodArcForCostClass;
%rename (isFullNeighborhood) Model::NodeNeighborsByCostClass::IsFullNeighborhood;
%typemap(javacode) operations_research::routing::Model::NodeNeighborsByCostClass %{
  private Model routingModelRef;
  private boolean computed;
  private boolean cached;

  void initCached(Model model) {
    this.routingModelRef = model;
    this.computed = true;
    this.cached = true;
  }

  public void computeNeighbors(Model.NodeNeighborsParameters params) {
    if (cached) {
      throw new IllegalStateException("cannot recompute cached node neighbors");
    }
    if (params == null) {
      throw new NullPointerException("params must not be null");
    }
    if (routingModelRef == null || routingModelRef.costVar() == null) {
      throw new IllegalStateException("model must be closed before calling computeNeighbors");
    }
    if (params.getNumNeighbors() < 0) {
      throw new IllegalArgumentException("num_neighbors must be non-negative");
    }
    computeNeighborsNative(params);
    computed = true;
  }

  public int[] getIncomingNeighborsOfNodeForCostClass(int cost_class, int node_index) {
    if (!computed) {
      throw new IllegalStateException("computeNeighbors must be called first");
    }
    if (routingModelRef == null) {
      throw new IllegalStateException("node neighbors is not bound to a model");
    }
    if (cost_class < 0 || cost_class >= routingModelRef.getCostClassesCount()) {
      throw new IndexOutOfBoundsException("cost_class index out of range");
    }
    long numIndices = (long) routingModelRef.size() + routingModelRef.vehicles();
    if (node_index < 0 || node_index >= numIndices) {
      throw new IndexOutOfBoundsException("node_index out of range");
    }
    return getIncomingNeighborsOfNodeForCostClassNative(cost_class, node_index);
  }

  public int[] getOutgoingNeighborsOfNodeForCostClass(int cost_class, int node_index) {
    if (!computed) {
      throw new IllegalStateException("computeNeighbors must be called first");
    }
    if (routingModelRef == null) {
      throw new IllegalStateException("node neighbors is not bound to a model");
    }
    if (cost_class < 0 || cost_class >= routingModelRef.getCostClassesCount()) {
      throw new IndexOutOfBoundsException("cost_class index out of range");
    }
    long numIndices = (long) routingModelRef.size() + routingModelRef.vehicles();
    if (node_index < 0 || node_index >= numIndices) {
      throw new IndexOutOfBoundsException("node_index out of range");
    }
    return getOutgoingNeighborsOfNodeForCostClassNative(cost_class, node_index);
  }

  public boolean isNeighborhoodArcForCostClass(int cost_class, long from, long to) {
    if (!computed) {
      throw new IllegalStateException("computeNeighbors must be called first");
    }
    if (routingModelRef == null) {
      throw new IllegalStateException("node neighbors is not bound to a model");
    }
    if (cost_class < 0 || cost_class >= routingModelRef.getCostClassesCount()) {
      throw new IndexOutOfBoundsException("cost_class index out of range");
    }
    long numIndices = (long) routingModelRef.size() + routingModelRef.vehicles();
    if (from < 0 || from >= numIndices) {
      throw new IndexOutOfBoundsException("from index out of range");
    }
    if (to < 0 || to >= numIndices) {
      throw new IndexOutOfBoundsException("to index out of range");
    }
    if (!routingModelRef.hasVehicleWithCostClassIndex(cost_class)) {
      return false;
    }
    return isNeighborhoodArcForCostClassNative(cost_class, from, to);
  }
%}

// routing::Model
%unignore Model;
%unignore Model::Model;
// Map transit callback to Java @FunctionalInterface types.
// This replaces the RoutingTransitCallback[1-2] in the Java proxy class
%typemap(javaimports) Model %{
import com.google.errorprone.annotations.CanIgnoreReturnValue;
// Types from ConstraintSolver
import com.google.ortools.constraintsolver.Assignment;
import com.google.ortools.constraintsolver.DecisionBuilder;
import com.google.ortools.constraintsolver.IntVar;
import com.google.ortools.constraintsolver.IntervalVar;
import com.google.ortools.constraintsolver.LocalSearchFilter;
import com.google.ortools.constraintsolver.LocalSearchOperator;
import com.google.ortools.constraintsolver.SearchMonitor;
import com.google.ortools.constraintsolver.Solver;
// Used to wrap Domain
import com.google.ortools.util.Domain;
// Used to wrap route constraint evaluator
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/Function.html
import java.util.function.Function;
// Used to wrap RoutingTransitCallback2
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/LongBinaryOperator.html
import java.util.function.LongBinaryOperator;
// Used to wrap std::function<bool(int64_t)>
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/LongPredicate.html
import java.util.function.LongPredicate;
// Used to wrap RoutingTransitCallback1
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/LongUnaryOperator.html
import java.util.function.LongUnaryOperator;
%}

// Explicitly ignored C++ overloads (either unsupported in Java SWIG or replaced
// by cleaner %extend wrappers below).
%ignore Model::AddDimensionDependentDimensionWithVehicleCapacity;
%ignore Model::AddRequiredTypeAlternativesWhenAddingType;
%ignore Model::AddRequiredTypeAlternativesWhenRemovingType;
%ignore Model::AddSameActivityGroup;
%ignore Model::AddSameVehicleRequiredTypeAlternatives;
%ignore Model::ApplyLocks;
%ignore Model::CheckLimit;
%ignore Model::FastSolveFromAssignmentWithParameters;
%ignore Model::GetDeliveryIndexPairs;
%ignore Model::GetDeliveryPosition;
%ignore Model::GetDimensionResourceGroupIndex;
%ignore Model::GetDimensionResourceGroupIndices;
%ignore Model::GetDisjunctionNodeIndices;
%ignore Model::GetFirstMatchingPickupDeliverySibling;
%ignore Model::GetGlobalDimensionCumulOptimizers;
%ignore Model::GetHardTypeIncompatibilitiesOfType;
%ignore Model::GetLocalDimensionCumulMPOptimizers;
%ignore Model::GetLocalDimensionCumulOptimizers;
%ignore Model::GetMutableGlobalCumulOptimizer;
%ignore Model::GetMutableLocalCumulOptimizer;
%ignore Model::GetMutableLocalCumulMPOptimizer;
%ignore Model::GetOrCreateNodeNeighborsByCostClass;
%ignore Model::GetPairIndicesOfType;
%ignore Model::GetPerfectBinaryDisjunctions;
%ignore Model::GetPickupIndexPairs;
%ignore Model::GetPickupPosition;
%ignore Model::GetRequiredTypeAlternativesWhenAddingType;
%ignore Model::GetRequiredTypeAlternativesWhenRemovingType;
%ignore Model::GetResourceGroup;
%ignore Model::GetResourceGroups;
%ignore Model::GetRouteCost;
%ignore Model::GetRoutesFromAssignment;
%ignore Model::GetSameActivityGroupOfIndex;
%ignore Model::GetSameActivityGroups;
%ignore Model::GetSameActivityGroupsCount;
%ignore Model::GetSameActivityIndicesOfGroup;
%ignore Model::GetSameActivityIndicesOfIndex;
%ignore Model::GetSameVehicleClassArcs;
%ignore Model::GetSameVehicleIndicesOfIndex;
%ignore Model::GetSameVehicleRequiredTypeAlternativesOfType;
%ignore Model::GetSingleNodesOfType;
%ignore Model::GetSoftSameVehicleCost;
%ignore Model::GetSoftSameVehicleIndices;
%ignore Model::GetTemporalTypeIncompatibilitiesOfType;
%ignore Model::GetVehicleOfClass;
%ignore Model::GetVehicleTypeContainer;
%ignore Model::GetVehiclesOfSameClass;
%ignore Model::HasVehicleWithCostClassIndex;
%ignore Model::IsVehicleUsedWhenEmpty;
%ignore Model::MakeGuidedSlackFinalizer;
%ignore Model::MakeSelfDependentDimensionFinalizer;
%ignore Model::MakeStateDependentTransit;
%ignore Model::PackCumulsOfOptimizerDimensionsFromAssignment;
%ignore Model::RegisterStateDependentTransitCallback;
%ignore Model::RemainingTime;
%ignore Model::SetAllowedVehiclesForIndex;
%ignore Model::SetAssignmentFromOtherModelAssignment;
%ignore Model::SetPathEnergyCostOfVehicle;
%ignore Model::SetPathEnergyCostsOfVehicle;
%ignore Model::SetVehicleUsedWhenEmpty;
%ignore Model::SolveFromAssignmentWithParameters;
%ignore Model::SolveFromAssignmentsWithParameters;
%ignore Model::SolveWithIteratedLocalSearch;
%ignore Model::SolveWithParameters;
%ignore Model::StateDependentTransitCallback;
%ignore Model::TransitCallback;
%ignore Model::UnaryTransitCallbackOrNull;
%ignore Model::kNoDimension;
%ignore Model::kNoDisjunction;

// Constants on Model.
%unignore Model::kNoPenalty;
%unignore Model::getKNoDisjunction;
%unignore Model::getKNoDimension;
%extend Model {
  static int getKNoDisjunction() {
    return operations_research::routing::Model::kNoDisjunction.value();
  }
  static int getKNoDimension() {
    return operations_research::routing::Model::kNoDimension.value();
  }
}

%rename (activeVar) Model::ActiveVar;
%rename (activeVehicleVar) Model::ActiveVehicleVar;
%rename (addAllActive) Model::AddAllActive;
%rename (addAtSolutionCallback) Model::AddAtSolutionCallback;

%rename (addConstantDimension) Model::AddConstantDimension;
%rename (addConstantDimensionWithSlack) Model::AddConstantDimensionWithSlack;
%rename (addVectorDimension) Model::AddVectorDimension;
%rename (addMatrixDimension) Model::AddMatrixDimension;
%javamethodmodifiers Model::AddDimension "@CanIgnoreReturnValue\n  public";
%rename (addDimension) Model::AddDimension;
%javamethodmodifiers Model::AddDimensionWithVehicleCapacity "@CanIgnoreReturnValue\n  public";
%rename (addDimensionWithVehicleCapacity) Model::AddDimensionWithVehicleCapacity;
%javamethodmodifiers Model::AddDimensionWithVehicleTransitAndCapacity "@CanIgnoreReturnValue\n  public";
%rename (addDimensionWithVehicleTransitAndCapacity) Model::AddDimensionWithVehicleTransitAndCapacity;
%javamethodmodifiers Model::AddDimensionWithVehicleTransits "@CanIgnoreReturnValue\n  public";
%rename (addDimensionWithVehicleTransits) Model::AddDimensionWithVehicleTransits;

%rename (addDisjunction) Model::AddDisjunction;
%extend Model {
  /// Adds a disjunction constraint on the indices.
  ///
  /// Exactly 'max_cardinality' of the indices are active.
  ///
  /// If a penalty is given, at most 'max_cardinality' of the indices can be
  /// active, and if less are active, 'penalty' is payed per inactive index
  /// if the penalty cost is set to `PENALIZE_PER_INACTIVE`. This is
  /// equivalent to adding the constraint:
  ///     p + Sum(i)active[i] == max_cardinality
  /// where p is an integer variable. If the penalty cost is set to
  /// `PENALIZE_ONCE`, then 'penalty' is payed once if there are less than
  /// `max_cardinality` of the indices active. This is equivalent to adding the
  /// constraint:
  ///     p == (Sum(i)active[i] != max_cardinality)
  /// where p is a boolean variable. The following cost is added to the cost
  /// function: p * penalty. @param[in] penalty must be positive to make the
  /// disjunction optional; a negative penalty will force 'max_cardinality'
  /// indices of the disjunction to be performed, and therefore p == 0.
  /// Note: passing a vector with a single index will model an optional
  ///       index
  /// with a penalty cost if it is not visited. @warning Start and end
  /// indices of any vehicle cannot be part of a disjunction.
  DisjunctionIndex AddDisjunction(
      const std::vector<int64_t>& indices,
      int64_t penalty = operations_research::routing::Model::kNoPenalty,
      int64_t max_cardinality = 1,
      operations_research::routing::Model::PenaltyCostBehavior
          penalty_cost_behavior = operations_research::routing::Model::
              PenaltyCostBehavior::PENALIZE_ONCE) {
    return $self->AddDisjunction(
        absl::Span<const int64_t>(indices), penalty, max_cardinality,
        penalty_cost_behavior);
  }
}
%rename (addEnterSearchCallback) Model::AddEnterSearchCallback;
%rename (addHardTypeIncompatibility) Model::AddHardTypeIncompatibility;
%rename (addIntervalToAssignment) Model::AddIntervalToAssignment;
%rename (addLocalSearchFilter) Model::AddLocalSearchFilter;
%rename (addLocalSearchOperator) Model::AddLocalSearchOperator;
%rename (addPickupAndDelivery) Model::AddPickupAndDelivery;
%rename (addPickupAndDeliverySets) Model::AddPickupAndDeliverySets;
%rename (addResourceGroup) Model::AddResourceGroup;
%rename (addRestoreDimensionValuesResetCallback) Model::AddRestoreDimensionValuesResetCallback;
%rename (addSearchMonitor) Model::AddSearchMonitor;
%rename (addSoftSameVehicleConstraint) Model::AddSoftSameVehicleConstraint;
%rename (addTemporalTypeIncompatibility) Model::AddTemporalTypeIncompatibility;
%rename (addToAssignment) Model::AddToAssignment;
%rename (addVariableMaximizedByFinalizer) Model::AddVariableMaximizedByFinalizer;
%rename (addVariableMinimizedByFinalizer) Model::AddVariableMinimizedByFinalizer;
%rename (addVariableTargetToFinalizer) Model::AddVariableTargetToFinalizer;
%rename (addWeightedVariableMaximizedByFinalizer) Model::AddWeightedVariableMaximizedByFinalizer;
%rename (addWeightedVariableMinimizedByFinalizer) Model::AddWeightedVariableMinimizedByFinalizer;
%rename (addWeightedVariableTargetToFinalizer) Model::AddWeightedVariableTargetToFinalizer;
%rename (applyLocksToAllVehicles) Model::ApplyLocksToAllVehicles;
%rename (arcIsMoreConstrainedThanArc) Model::ArcIsMoreConstrainedThanArc;
%rename (areRoutesInterdependent) Model::AreRoutesInterdependent;
%rename (assignmentToRoutes) Model::AssignmentToRoutes;
%rename (cancelSearch) Model::CancelSearch;
%rename (checkIfAssignmentIsFeasible) Model::CheckIfAssignmentIsFeasible;
%rename (closeModel) Model::CloseModel;
%rename (closeModelWithParameters) Model::CloseModelWithParameters;
%rename (compactAndCheckAssignment) Model::CompactAndCheckAssignment;
%rename (compactAssignment) Model::CompactAssignment;
%rename (computeLowerBound) Model::ComputeLowerBound;
%rename (costVar) Model::CostVar;
%rename (costsAreHomogeneousAcrossVehicles) Model::CostsAreHomogeneousAcrossVehicles;
%rename (debugOutputAssignment) Model::DebugOutputAssignment;
%rename (enableDeepSerialization) Model::enable_deep_serialization;
%rename (end) Model::End;
%rename (getAllDimensionNames) Model::GetAllDimensionNames;
%rename (getAmortizedLinearCostFactorOfVehicles) Model::GetAmortizedLinearCostFactorOfVehicles;
%rename (getAmortizedQuadraticCostFactorOfVehicles) Model::GetAmortizedQuadraticCostFactorOfVehicles;
%rename (getArcCostForClass) Model::GetArcCostForClass;
%rename (getArcCostForFirstSolution) Model::GetArcCostForFirstSolution;
%rename (getArcCostForVehicle) Model::GetArcCostForVehicle;
%rename (getAutomaticFirstSolutionStrategy) Model::GetAutomaticFirstSolutionStrategy;
%rename (getCostClassIndexOfVehicle) Model::GetCostClassIndexOfVehicle;
%rename (getCostClassesCount) Model::GetCostClassesCount;
%rename (getDepot) Model::GetDepot;
%rename (getDimensionOrDie) Model::GetDimensionOrDie;
%rename (getDimensions) Model::GetDimensions;
%rename (getDimensionsWithGlobalCumulOptimizers) Model::GetDimensionsWithGlobalCumulOptimizers;
%rename (getDimensionsWithLocalCumulOptimizers) Model::GetDimensionsWithLocalCumulOptimizers;
%rename (getDimensionsWithSoftOrSpanCosts) Model::GetDimensionsWithSoftOrSpanCosts;
%rename (getDisjunctionIndices) Model::GetDisjunctionIndices;
%extend Model {  // Overload, same as for Model::AddDisjunction.
  std::vector<DisjunctionIndex> GetDisjunctionIndices(int64_t index) const {
    if (index < 0 || index >= $self->Size() + $self->vehicles()) {
      throw std::out_of_range("index out of range");
    }
    absl::Span<const operations_research::routing::DisjunctionIndex> indices =
        $self->GetDisjunctionIndices(index);
    return std::vector<operations_research::routing::DisjunctionIndex>(
        indices.begin(), indices.end());
  }
}
%rename (getDisjunctionMaxCardinality) Model::GetDisjunctionMaxCardinality;
%rename (getDisjunctionMinCardinality) Model::GetDisjunctionMinCardinality;
%rename (getDisjunctionSoftMaxCardinality) Model::GetDisjunctionSoftMaxCardinality;
%rename (getDisjunctionSoftMaxPenalty) Model::GetDisjunctionSoftMaxPenalty;
%rename (getDisjunctionSoftMaxPenaltyCostBehavior) Model::GetDisjunctionSoftMaxPenaltyCostBehavior;
%rename (getDisjunctionSoftMinCardinality) Model::GetDisjunctionSoftMinCardinality;
%rename (getDisjunctionSoftMinPenalty) Model::GetDisjunctionSoftMinPenalty;
%rename (getDisjunctionSoftMinPenaltyCostBehavior) Model::GetDisjunctionSoftMinPenaltyCostBehavior;
%rename (getDisjunctionPenalty) Model::GetDisjunctionPenalty;
%rename (getFirstSolutionHint) Model::GetFirstSolutionHint;
%rename (getFixedCostOfVehicle) Model::GetFixedCostOfVehicle;
%rename (getHomogeneousCost) Model::GetHomogeneousCost;
%rename (getMaximumNumberOfActiveVehicles) Model::GetMaximumNumberOfActiveVehicles;
%rename (getMutableDimension) Model::GetMutableDimension;
%rename (getNonZeroCostClassesCount) Model::GetNonZeroCostClassesCount;
%rename (getNumOfSingletonNodes) Model::GetNumOfSingletonNodes;
%rename (getNumberOfDecisionsInFirstSolution) Model::GetNumberOfDecisionsInFirstSolution;
%rename (getNumberOfDisjunctions) Model::GetNumberOfDisjunctions;
%rename (getNumberOfRejectsInFirstSolution) Model::GetNumberOfRejectsInFirstSolution;
%rename (getNumberOfSoftSameVehicleConstraints) Model::GetNumberOfSoftSameVehicleConstraints;
%rename (getNumberOfVisitTypes) Model::GetNumberOfVisitTypes;
%rename (getPathsMetadata) Model::GetPathsMetadata;
%rename (getPickupAndDeliveryPolicyOfVehicle) Model::GetPickupAndDeliveryPolicyOfVehicle;
%rename (getPrimaryConstrainedDimension) Model::GetPrimaryConstrainedDimension;
%rename (getSubSolverStatistics) Model::GetSubSolverStatistics;
%rename (getUnaryDimensions) Model::GetUnaryDimensions;
%rename (getVehicleClassIndexOfVehicle) Model::GetVehicleClassIndexOfVehicle;
%rename (getVehicleClassesCount) Model::GetVehicleClassesCount;
%rename (getVisitType) Model::GetVisitType;
%rename (getVisitTypePolicy) Model::GetVisitTypePolicy;
%rename (hasDimension) Model::HasDimension;
%rename (hasGlobalCumulOptimizer) Model::HasGlobalCumulOptimizer;
%rename (hasHardDisjunctions) Model::HasHardDisjunctions;
%rename (hasHardTypeIncompatibilities) Model::HasHardTypeIncompatibilities;
%rename (hasLocalCumulOptimizer) Model::HasLocalCumulOptimizer;
%rename (hasSameVehicleTypeRequirements) Model::HasSameVehicleTypeRequirements;
%rename (hasTemporalTypeIncompatibilities) Model::HasTemporalTypeIncompatibilities;
%rename (hasTemporalTypeRequirements) Model::HasTemporalTypeRequirements;
%rename (hasTypeRegulations) Model::HasTypeRegulations;
%rename (ignoreDisjunctionsAlreadyForcedToZero) Model::IgnoreDisjunctionsAlreadyForcedToZero;
%rename (insertNodesInAssignmentWithParameters) Model::InsertNodesInAssignmentWithParameters;
%rename (isDelivery) Model::IsDelivery;
%rename (isEnd) Model::IsEnd;
%rename (isMatchingModel) Model::IsMatchingModel;
%rename (isPickup) Model::IsPickup;
%rename (isStart) Model::IsStart;
%rename (isVehicleAllowedForIndex) Model::IsVehicleAllowedForIndex;
%rename (isVehicleUsed) Model::IsVehicleUsed;
%rename (makeDisjunction) Model::MakeDisjunction;
%extend Model {  // Overload, same as for Model::AddDisjunction.
  DisjunctionIndex MakeDisjunction(const std::vector<int64_t>& indices) {
    return $self->MakeDisjunction(absl::Span<const int64_t>(indices));
  }
}
%rename (mutablePreAssignment) Model::MutablePreAssignment;
%rename (next) Model::Next;
%rename (nextVar) Model::NextVar;
%rename (nexts) Model::Nexts;
%rename (objectiveLowerBound) Model::objective_lower_bound;
%rename (preAssignment) Model::PreAssignment;
%rename (readAssignment) Model::ReadAssignment;
%rename (readAssignmentFromRoutes) Model::ReadAssignmentFromRoutes;

%rename (registerUnaryTransitVector) Model::RegisterUnaryTransitVector;
%rename (registerUnaryTransitCallback) Model::RegisterUnaryTransitCallback;

%rename (registerTransitMatrix) Model::RegisterTransitMatrix;
%rename (registerTransitCallback) Model::RegisterTransitCallback;

%rename (resourceVar) Model::ResourceVar;
%rename (resourceVars) Model::ResourceVars;
%rename (restoreAssignment) Model::RestoreAssignment;
%rename (routesToAssignment) Model::RoutesToAssignment;
%rename (searchStats) Model::search_stats;
%rename (setAmortizedCostFactorsOfAllVehicles) Model::SetAmortizedCostFactorsOfAllVehicles;
%rename (setAmortizedCostFactorsOfVehicle) Model::SetAmortizedCostFactorsOfVehicle;
%rename (setArcCostEvaluatorOfAllVehicles) Model::SetArcCostEvaluatorOfAllVehicles;
%rename (setArcCostEvaluatorOfVehicle) Model::SetArcCostEvaluatorOfVehicle;
%rename (setDisjunctionHardMaximum) Model::SetDisjunctionHardMaximum;
%rename (setDisjunctionHardMinimum) Model::SetDisjunctionHardMinimum;
%rename (setDisjunctionSoftMaximum) Model::SetDisjunctionSoftMaximum;
%rename (setDisjunctionSoftMinimum) Model::SetDisjunctionSoftMinimum;
%rename (setFirstSolutionEvaluator) Model::SetFirstSolutionEvaluator;
%rename (setFirstSolutionHint) Model::SetFirstSolutionHint;
%rename (setFixedCostOfAllVehicles) Model::SetFixedCostOfAllVehicles;
%rename (setFixedCostOfVehicle) Model::SetFixedCostOfVehicle;
%rename (setMaximumNumberOfActiveVehicles) Model::SetMaximumNumberOfActiveVehicles;
%rename (setPickupAndDeliveryPolicyOfAllVehicles) Model::SetPickupAndDeliveryPolicyOfAllVehicles;
%rename (setPickupAndDeliveryPolicyOfVehicle) Model::SetPickupAndDeliveryPolicyOfVehicle;
%rename (setPrimaryConstrainedDimension) Model::SetPrimaryConstrainedDimension;
%rename (setVisitType) Model::SetVisitType;
%rename (size) Model::Size;
%rename (solve) Model::Solve;
%rename (start) Model::Start;
%rename (status) Model::status;
%rename (timeBuffer) Model::TimeBuffer;
%rename (unperformedPenalty) Model::UnperformedPenalty;
%rename (unperformedPenaltyOrValue) Model::UnperformedPenaltyOrValue;
%rename (updateTimeLimit) Model::UpdateTimeLimit;
%rename (vehicleIndex) Model::VehicleIndex;
%rename (vehicleRouteConsideredVar) Model::VehicleRouteConsideredVar;
%rename (vehicleVar) Model::VehicleVar;
%rename (vehicleVars) Model::VehicleVars;
%rename (writeAssignment) Model::WriteAssignment;
%unignore Model::nodes;
%unignore Model::solver;
%unignore Model::vehicles;

// Extension wrappers on Model for absl::Span, absl::flat_hash_set,
// std::optional, std::deque, std::pair vectors, optional pointer outputs,
// and argument/state validation.
%unignore Model::setAllowedVehiclesForIndex;
%unignore Model::applyLocks;
%unignore Model::checkLimit;
%unignore Model::remainingTime;
%unignore Model::getDimensionResourceGroupIndex;
%unignore Model::getDimensionResourceGroupIndices;
%unignore Model::getResourceGroup;
%unignore Model::getResourceGroups;
%unignore Model::getSoftSameVehicleIndices;
%unignore Model::getSoftSameVehicleCost;
%unignore Model::getDisjunctionNodeIndices;
%unignore Model::getPerfectBinaryDisjunctions;
%unignore Model::getPickupPosition;
%unignore Model::getDeliveryPosition;
%unignore Model::getFirstMatchingPickupDeliverySibling;
%unignore Model::getSingleNodesOfType;
%unignore Model::getPairIndicesOfType;
%unignore Model::getHardTypeIncompatibilitiesOfType;
%unignore Model::getTemporalTypeIncompatibilitiesOfType;
%unignore Model::addSameVehicleRequiredTypeAlternatives;
%unignore Model::addRequiredTypeAlternativesWhenAddingType;
%unignore Model::addRequiredTypeAlternativesWhenRemovingType;
%unignore Model::getSameVehicleRequiredTypeAlternativesOfType;
%unignore Model::getRequiredTypeAlternativesWhenAddingType;
%unignore Model::getRequiredTypeAlternativesWhenRemovingType;
%unignore Model::setPathEnergyCostOfVehicle;
%unignore Model::setPathEnergyCostsOfVehicle;
%unignore Model::addRouteConstraint;
%unignore Model::getRouteCost;
%unignore Model::setVehicleUsedWhenEmpty;
%unignore Model::isVehicleUsedWhenEmpty;
%unignore Model::hasVehicleWithCostClassIndex;
%unignore Model::getVehicleOfClass;
%unignore Model::getVehicleTypeContainer;
%unignore Model::getOrCreateNodeNeighborsByCostClass;
%unignore Model::makeGuidedSlackFinalizer;
%unignore Model::makeSelfDependentDimensionFinalizer;
%unignore Model::solveWithParameters;
%unignore Model::solveWithIteratedLocalSearch;
%unignore Model::setAssignmentFromOtherModelAssignment;
%unignore Model::solveFromAssignmentWithParameters;
%unignore Model::solveFromAssignmentsWithParameters;
%unignore Model::fastSolveFromAssignmentWithParameters;
%unignore Model::getRoutesFromAssignment;
%unignore Model::packCumulsOfOptimizerDimensionsFromAssignment;
%unignore Model::getSameVehicleIndicesOfIndex;
%unignore Model::addSameActivityGroup;
%unignore Model::getSameActivityIndicesOfIndex;
%unignore Model::getSameActivityGroupOfIndex;
%unignore Model::getSameActivityGroups;
%unignore Model::getSameActivityGroupsCount;
%unignore Model::getSameActivityIndicesOfGroup;
%unignore Model::getVehiclesOfSameClass;
%unignore Model::getSameVehicleClassArcs;
%newobject Model::getPickupPosition;
%newobject Model::getDeliveryPosition;
%extend Model {
  void setAllowedVehiclesForIndex(const std::vector<int>& vehicles,
                                  int64_t index) {
    $self->SetAllowedVehiclesForIndex(absl::Span<const int>(vehicles), index);
  }
  operations_research::IntVar* applyLocks(const std::vector<int64_t>& locks) {
    return $self->ApplyLocks(absl::Span<const int64_t>(locks));
  }
  bool checkLimit(absl::Duration offset = absl::ZeroDuration()) {
    ::CheckModelClosed(*$self, "checkLimit");
    return $self->CheckLimit(offset);
  }
  absl::Duration remainingTime() const {
    ::CheckModelClosed(*$self, "remainingTime");
    return $self->RemainingTime();
  }
  std::vector<int> getDimensionResourceGroupIndices(
      const Dimension* dimension) const {
    if (dimension == nullptr) {
      throw ::RoutingNullPointerError("dimension must not be null");
    }
    if (dimension->model() != $self) {
      throw std::invalid_argument("dimension does not belong to this model");
    }
    ::CheckModelClosed(*$self, "getDimensionResourceGroupIndices");
    absl::Span<const int> indices =
        $self->GetDimensionResourceGroupIndices(dimension);
    return std::vector<int>(indices.begin(), indices.end());
  }
  int getDimensionResourceGroupIndex(const Dimension* dimension) const {
    if (dimension == nullptr) {
      throw ::RoutingNullPointerError("dimension must not be null");
    }
    if (dimension->model() != $self) {
      throw std::invalid_argument("dimension does not belong to this model");
    }
    ::CheckModelClosed(*$self, "getDimensionResourceGroupIndex");
    absl::Span<const int> indices =
        $self->GetDimensionResourceGroupIndices(dimension);
    if (indices.size() != 1) {
      throw ::RoutingIllegalStateError(
          "dimension must be attached to exactly one resource group");
    }
    return indices[0];
  }
  Model::ResourceGroup* getResourceGroup(int rg_index) const {
    if (rg_index < 0 ||
        rg_index >= static_cast<int>($self->GetResourceGroups().size())) {
      throw std::out_of_range("resource group index out of range");
    }
    return $self->GetResourceGroup(rg_index);
  }
  std::vector<Model::ResourceGroup*> getResourceGroups() const {
    const auto& groups = $self->GetResourceGroups();
    std::vector<operations_research::routing::Model::ResourceGroup*> result;
    result.reserve(groups.size());
    for (const auto& group : groups) {
      result.push_back(group.get());
    }
    return result;
  }
  const std::vector<int64_t>& getSoftSameVehicleIndices(int index) const {
    if (index < 0 || index >= $self->GetNumberOfSoftSameVehicleConstraints()) {
      throw std::out_of_range(
          "soft same vehicle constraint index out of range");
    }
    return $self->GetSoftSameVehicleIndices(index);
  }
  int64_t getSoftSameVehicleCost(int index) const {
    if (index < 0 || index >= $self->GetNumberOfSoftSameVehicleConstraints()) {
      throw std::out_of_range(
          "soft same vehicle constraint index out of range");
    }
    return $self->GetSoftSameVehicleCost(index);
  }
  std::vector<int64_t> getDisjunctionNodeIndices(
      operations_research::routing::DisjunctionIndex index) const {
    if (index.value() < 0 ||
        index.value() >= $self->GetNumberOfDisjunctions()) {
      throw std::out_of_range("disjunction index out of range");
    }
    absl::Span<const int64_t> indices = $self->GetDisjunctionNodeIndices(index);
    return std::vector<int64_t>(indices.begin(), indices.end());
  }
  std::vector<std::vector<int64_t>> getPerfectBinaryDisjunctions() const {
    const std::vector<std::pair<int64_t, int64_t>> pairs =
        $self->GetPerfectBinaryDisjunctions();
    std::vector<std::vector<int64_t>> result;
    result.reserve(pairs.size());
    for (const auto& p : pairs) {
      result.push_back({p.first, p.second});
    }
    return result;
  }
  Model::PickupDeliveryPosition* getPickupPosition(int64_t node_index) const {
    std::optional<operations_research::routing::Model::PickupDeliveryPosition>
        pos = $self->GetPickupPosition(node_index);
    if (!pos.has_value()) return nullptr;
    return new operations_research::routing::Model::PickupDeliveryPosition(
        pos.value());
  }
  Model::PickupDeliveryPosition* getDeliveryPosition(int64_t node_index) const {
    std::optional<operations_research::routing::Model::PickupDeliveryPosition>
        pos = $self->GetDeliveryPosition(node_index);
    if (!pos.has_value()) return nullptr;
    return new operations_research::routing::Model::PickupDeliveryPosition(
        pos.value());
  }
  std::optional<int64_t> getFirstMatchingPickupDeliverySibling(
      int64_t node, std::function<bool(int64_t)> is_match) const {
    return $self->GetFirstMatchingPickupDeliverySibling(node, is_match);
  }
  const std::vector<int>& getSingleNodesOfType(int type) const {
    ::CheckModelClosed(*$self, "getSingleNodesOfType");
    if (type < 0 || type >= $self->GetNumberOfVisitTypes()) {
      throw std::out_of_range("visit type out of range");
    }
    return $self->GetSingleNodesOfType(type);
  }
  const std::vector<int>& getPairIndicesOfType(int type) const {
    ::CheckModelClosed(*$self, "getPairIndicesOfType");
    if (type < 0 || type >= $self->GetNumberOfVisitTypes()) {
      throw std::out_of_range("visit type out of range");
    }
    return $self->GetPairIndicesOfType(type);
  }
  std::vector<int> getHardTypeIncompatibilitiesOfType(int type) const {
    const absl::flat_hash_set<int>& types =
        $self->GetHardTypeIncompatibilitiesOfType(type);
    std::vector<int> result(types.begin(), types.end());
    std::sort(result.begin(), result.end());
    return result;
  }
  std::vector<int> getTemporalTypeIncompatibilitiesOfType(int type) const {
    const absl::flat_hash_set<int>& types =
        $self->GetTemporalTypeIncompatibilitiesOfType(type);
    std::vector<int> result(types.begin(), types.end());
    std::sort(result.begin(), result.end());
    return result;
  }
  void addSameVehicleRequiredTypeAlternatives(
      int dependent_type, const std::vector<int>& required_type_alternatives) {
    $self->AddSameVehicleRequiredTypeAlternatives(
        dependent_type,
        absl::flat_hash_set<int>(required_type_alternatives.begin(),
                                 required_type_alternatives.end()));
  }
  void addRequiredTypeAlternativesWhenAddingType(
      int dependent_type, const std::vector<int>& required_type_alternatives) {
    $self->AddRequiredTypeAlternativesWhenAddingType(
        dependent_type,
        absl::flat_hash_set<int>(required_type_alternatives.begin(),
                                 required_type_alternatives.end()));
  }
  void addRequiredTypeAlternativesWhenRemovingType(
      int dependent_type, const std::vector<int>& required_type_alternatives) {
    $self->AddRequiredTypeAlternativesWhenRemovingType(
        dependent_type,
        absl::flat_hash_set<int>(required_type_alternatives.begin(),
                                 required_type_alternatives.end()));
  }
  std::vector<std::vector<int>> getSameVehicleRequiredTypeAlternativesOfType(
      int type) const {
    const auto& sets = $self->GetSameVehicleRequiredTypeAlternativesOfType(type);
    std::vector<std::vector<int>> result;
    result.reserve(sets.size());
    for (const auto& s : sets) {
      std::vector<int> v(s.begin(), s.end());
      std::sort(v.begin(), v.end());
      result.push_back(std::move(v));
    }
    return result;
  }
  std::vector<std::vector<int>> getRequiredTypeAlternativesWhenAddingType(
      int type) const {
    const auto& sets = $self->GetRequiredTypeAlternativesWhenAddingType(type);
    std::vector<std::vector<int>> result;
    result.reserve(sets.size());
    for (const auto& s : sets) {
      std::vector<int> v(s.begin(), s.end());
      std::sort(v.begin(), v.end());
      result.push_back(std::move(v));
    }
    return result;
  }
  std::vector<std::vector<int>> getRequiredTypeAlternativesWhenRemovingType(
      int type) const {
    const auto& sets = $self->GetRequiredTypeAlternativesWhenRemovingType(type);
    std::vector<std::vector<int>> result;
    result.reserve(sets.size());
    for (const auto& s : sets) {
      std::vector<int> v(s.begin(), s.end());
      std::sort(v.begin(), v.end());
      result.push_back(std::move(v));
    }
    return result;
  }
  void setPathEnergyCostOfVehicle(const std::string& force,
                                  const std::string& distance,
                                  int64_t cost_per_unit, int vehicle) {
    ::CheckVehicleIndex(*$self, vehicle);
    if (cost_per_unit < 0) {
      throw std::invalid_argument("cost_per_unit must be non-negative");
    }
    $self->SetPathEnergyCostOfVehicle(force, distance, cost_per_unit, vehicle);
  }
  void setPathEnergyCostsOfVehicle(const std::string& force,
                                   const std::string& distance,
                                   int64_t threshold,
                                   int64_t cost_per_unit_below_threshold,
                                   int64_t cost_per_unit_above_threshold,
                                   int vehicle) {
    ::CheckVehicleIndex(*$self, vehicle);
    if (threshold < 0 || cost_per_unit_below_threshold < 0 ||
        cost_per_unit_above_threshold < 0) {
      throw std::invalid_argument("energy cost parameters must be non-negative");
    }
    $self->SetPathEnergyCostsOfVehicle(
        force, distance, threshold, cost_per_unit_below_threshold,
        cost_per_unit_above_threshold, vehicle);
  }
  void addRouteConstraint(
      std::function<std::optional<int64_t>(const std::vector<int64_t>&)>
          route_evaluator,
      bool costs_are_homogeneous_across_vehicles = false) {
    $self->AddRouteConstraint(
        [evaluator = std::move(route_evaluator)](
            absl::Span<const int64_t> route) -> std::optional<int64_t> {
          return evaluator(std::vector<int64_t>(route.begin(), route.end()));
        },
        costs_are_homogeneous_across_vehicles);
  }
  std::optional<int64_t> getRouteCost(const std::vector<int64_t>& route) const {
    return $self->GetRouteCost(absl::Span<const int64_t>(route));
  }
  void setVehicleUsedWhenEmpty(bool is_used, int vehicle) {
    ::CheckVehicleIndex(*$self, vehicle);
    $self->SetVehicleUsedWhenEmpty(is_used, vehicle);
  }
  bool isVehicleUsedWhenEmpty(int vehicle) const {
    ::CheckVehicleIndex(*$self, vehicle);
    return $self->IsVehicleUsedWhenEmpty(vehicle);
  }
  bool hasVehicleWithCostClassIndex(
      operations_research::routing::CostClassIndex cost_class_index) const {
    ::CheckModelClosed(*$self, "hasVehicleWithCostClassIndex");
    if (cost_class_index.value() < 0) {
      return false;
    }
    return $self->HasVehicleWithCostClassIndex(cost_class_index);
  }
  int getVehicleOfClass(
      operations_research::routing::VehicleClassIndex vehicle_class) const {
    ::CheckModelClosed(*$self, "getVehicleOfClass");
    if (vehicle_class.value() < 0) {
      throw std::out_of_range("vehicle_class index out of range");
    }
    return $self->GetVehicleOfClass(vehicle_class);
  }
  const Model::VehicleTypeContainer& getVehicleTypeContainer() const {
    ::CheckModelClosed(*$self, "getVehicleTypeContainer");
    return $self->GetVehicleTypeContainer();
  }
  const operations_research::routing::Model::NodeNeighborsByCostClass*
  getOrCreateNodeNeighborsByCostClass(
      const operations_research::routing::Model::NodeNeighborsParameters& params) {
    ::CheckModelClosed(*$self, "getOrCreateNodeNeighborsByCostClass");
    if (params.num_neighbors < 0) {
      throw std::invalid_argument("num_neighbors must be non-negative");
    }
    return $self->GetOrCreateNodeNeighborsByCostClass(params);
  }
  operations_research::DecisionBuilder* makeGuidedSlackFinalizer(
      const Dimension* dimension,
      std::function<int64_t(int64_t)> initializer) {
    if (dimension == nullptr) {
      throw ::RoutingNullPointerError("dimension must not be null");
    }
    if (dimension->model() != $self) {
      throw std::invalid_argument("dimension does not belong to this model");
    }
    if ($self->vehicles() == 0) {
      throw std::invalid_argument("model must have at least one vehicle");
    }
    if (!initializer) {
      throw ::RoutingNullPointerError("initializer must not be null");
    }
    return $self->MakeGuidedSlackFinalizer(dimension, std::move(initializer));
  }
  operations_research::DecisionBuilder* makeSelfDependentDimensionFinalizer(
      const Dimension* dimension) {
    if (dimension == nullptr) {
      throw ::RoutingNullPointerError("dimension must not be null");
    }
    if (dimension->model() != $self) {
      throw std::invalid_argument("dimension does not belong to this model");
    }
    if (dimension->base_dimension() != dimension) {
      throw std::invalid_argument("dimension must be self-dependent");
    }
    if ($self->vehicles() == 0) {
      throw std::invalid_argument("model must have at least one vehicle");
    }
    return $self->MakeSelfDependentDimensionFinalizer(dimension);
  }
  const operations_research::Assignment* solveWithParameters(
      const operations_research::routing::RoutingSearchParameters& search_parameters) {
    return $self->SolveWithParameters(search_parameters, nullptr);
  }
  const operations_research::Assignment* solveWithIteratedLocalSearch(
      const operations_research::routing::RoutingSearchParameters& search_parameters) {
    if (!search_parameters.has_iterated_local_search_parameters()) {
      throw std::invalid_argument(
          "search_parameters must have iterated_local_search_parameters set");
    }
    const std::vector<std::string> errors =
        operations_research::routing::FindErrorsInIteratedLocalSearchParameters(
            search_parameters.iterated_local_search_parameters());
    if (!errors.empty()) {
      std::string message = "invalid iterated_local_search_parameters: ";
      for (size_t i = 0; i < errors.size(); ++i) {
        if (i > 0) message += "; ";
        message += errors[i];
      }
      throw std::invalid_argument(message);
    }
    return $self->SolveWithIteratedLocalSearch(search_parameters);
  }
  void setAssignmentFromOtherModelAssignment(
      operations_research::Assignment* target_assignment,
      const Model* source_model,
      const operations_research::Assignment* source_assignment) {
    if (target_assignment == nullptr) {
      throw ::RoutingNullPointerError("target_assignment must not be null");
    }
    if (source_model == nullptr) {
      throw ::RoutingNullPointerError("source_model must not be null");
    }
    if (source_assignment == nullptr) {
      throw ::RoutingNullPointerError("source_assignment must not be null");
    }
    if (target_assignment->solver() != $self->solver()) {
      throw std::invalid_argument(
          "target_assignment does not belong to target model's solver");
    }
    if (source_assignment->solver() != source_model->solver()) {
      throw std::invalid_argument(
          "source_assignment does not belong to source_model's solver");
    }
    if (source_model->Size() != $self->Size() ||
        source_model->vehicles() != $self->vehicles()) {
      throw std::invalid_argument(
          "source_model must have the same size and number of vehicles as "
          "target model");
    }
    const int size = $self->Size();
    for (int i = 0; i < size; ++i) {
      const operations_research::IntVar* next_var = source_model->NextVar(i);
      if (!source_assignment->Contains(next_var) ||
          !source_assignment->Bound(next_var)) {
        throw std::invalid_argument(
            "source_assignment does not bind all next variables");
      }
    }
    if (!$self->CostsAreHomogeneousAcrossVehicles()) {
      for (int i = 0; i < size + $self->vehicles(); ++i) {
        const operations_research::IntVar* vehicle_var =
            source_model->VehicleVar(i);
        if (!source_assignment->Contains(vehicle_var) ||
            !source_assignment->Bound(vehicle_var)) {
          throw std::invalid_argument(
              "source_assignment does not bind all vehicle variables");
        }
      }
    }
    $self->SetAssignmentFromOtherModelAssignment(
        target_assignment, source_model, source_assignment);
  }
  const operations_research::Assignment* solveFromAssignmentWithParameters(
      const operations_research::Assignment* assignment,
      const operations_research::routing::RoutingSearchParameters& search_parameters) {
    return $self->SolveFromAssignmentWithParameters(
        assignment, search_parameters, nullptr);
  }
  const operations_research::Assignment* solveFromAssignmentsWithParameters(
      const std::vector<const operations_research::Assignment*>& assignments,
      const operations_research::routing::RoutingSearchParameters& search_parameters) {
    return $self->SolveFromAssignmentsWithParameters(
        assignments, search_parameters, nullptr);
  }
  const operations_research::Assignment* fastSolveFromAssignmentWithParameters(
      const operations_research::Assignment* assignment,
      const operations_research::routing::RoutingSearchParameters& search_parameters,
      bool check_solution_in_cp) {
    return $self->FastSolveFromAssignmentWithParameters(
        assignment, search_parameters, check_solution_in_cp, nullptr);
  }
  std::vector<std::vector<int64_t>> getRoutesFromAssignment(
      const operations_research::Assignment& assignment) {
    ::CheckModelClosed(*$self, "getRoutesFromAssignment");
    const int num_vehicles = $self->vehicles();
    const int model_size = $self->Size();
    const int num_indices = model_size + num_vehicles;
    std::vector<std::vector<int64_t>> routes(num_vehicles);
    for (int vehicle = 0; vehicle < num_vehicles; ++vehicle) {
      std::vector<int64_t>& route = routes[vehicle];
      int64_t index = $self->Start(vehicle);
      route.push_back(index);
      int num_visited_indices = 0;
      while (!$self->IsEnd(index)) {
        if (index < 0 || index >= model_size) {
          throw std::invalid_argument(
              "assignment contains out-of-range node index");
        }
        const operations_research::IntVar* const next_var =
            $self->NextVar(index);
        if (!assignment.Contains(next_var) || !assignment.Bound(next_var)) {
          throw std::invalid_argument(
              "assignment does not bind all route next variables");
        }
        index = assignment.Value(next_var);
        if (index < 0 || index >= num_indices) {
          throw std::invalid_argument(
              "assignment contains out-of-range next node index");
        }
        route.push_back(index);
        if (++num_visited_indices > model_size) {
          throw std::invalid_argument("assignment contains a cycle");
        }
      }
    }
    return routes;
  }
  const operations_research::Assignment*
  packCumulsOfOptimizerDimensionsFromAssignment(
      const operations_research::Assignment* original_assignment,
      absl::Duration duration_limit) {
    ::CheckModelClosed(*$self, "packCumulsOfOptimizerDimensionsFromAssignment");
    if (original_assignment != nullptr &&
        original_assignment->solver() != $self->solver()) {
      throw std::invalid_argument(
          "original_assignment does not belong to this model's solver");
    }
    return $self->PackCumulsOfOptimizerDimensionsFromAssignment(
        original_assignment, duration_limit, nullptr);
  }
  std::vector<int> getSameVehicleIndicesOfIndex(int node) const {
    ::CheckModelClosed(*$self, "getSameVehicleIndicesOfIndex");
    if (node < 0 || node >= $self->Size()) {
      throw std::out_of_range("node index out of range");
    }
    absl::Span<const int> indices = $self->GetSameVehicleIndicesOfIndex(node);
    return std::vector<int>(indices.begin(), indices.end());
  }
  void addSameActivityGroup(const std::vector<int>& nodes) {
    $self->AddSameActivityGroup(absl::Span<const int>(nodes));
  }
  std::vector<int> getSameActivityIndicesOfIndex(int node) const {
    ::CheckModelClosed(*$self, "getSameActivityIndicesOfIndex");
    if (node < 0 || node >= $self->Size()) {
      throw std::out_of_range("node index out of range");
    }
    absl::Span<const int> indices = $self->GetSameActivityIndicesOfIndex(node);
    return std::vector<int>(indices.begin(), indices.end());
  }
  int getSameActivityGroupOfIndex(int node) const {
    ::CheckModelClosed(*$self, "getSameActivityGroupOfIndex");
    if (node < 0 || node >= $self->Size()) {
      throw std::out_of_range("node index out of range");
    }
    return $self->GetSameActivityGroupOfIndex(node);
  }
  const std::vector<int>& getSameActivityGroups() const {
    ::CheckModelClosed(*$self, "getSameActivityGroups");
    return $self->GetSameActivityGroups();
  }
  int getSameActivityGroupsCount() const {
    ::CheckModelClosed(*$self, "getSameActivityGroupsCount");
    return $self->GetSameActivityGroupsCount();
  }
  std::vector<int> getSameActivityIndicesOfGroup(int group) const {
    ::CheckModelClosed(*$self, "getSameActivityIndicesOfGroup");
    if (group < 0 || group >= $self->GetSameActivityGroupsCount()) {
      throw std::out_of_range("group index out of range");
    }
    absl::Span<const int> indices = $self->GetSameActivityIndicesOfGroup(group);
    return std::vector<int>(indices.begin(), indices.end());
  }
  std::vector<int> getVehiclesOfSameClass(int64_t start_end_index) const {
    ::CheckModelClosed(*$self, "getVehiclesOfSameClass");
    if (start_end_index < 0 ||
        start_end_index >= $self->Size() + $self->vehicles()) {
      throw std::out_of_range("start_end_index out of range");
    }
    if (!$self->IsStart(start_end_index) && !$self->IsEnd(start_end_index)) {
      throw std::invalid_argument(
          "start_end_index must be a vehicle start or end index");
    }
    const std::deque<int>& vehicles =
        $self->GetVehiclesOfSameClass(start_end_index);
    return std::vector<int>(vehicles.begin(), vehicles.end());
  }
  std::vector<std::vector<int64_t>> getSameVehicleClassArcs(
      int64_t from_index, int64_t to_index) const {
    ::CheckModelClosed(*$self, "getSameVehicleClassArcs");
    const int64_t num_indices = $self->Size() + $self->vehicles();
    if (from_index < 0 || from_index >= num_indices) {
      throw std::out_of_range("from_index out of range");
    }
    if (to_index < 0 || to_index >= num_indices) {
      throw std::out_of_range("to_index out of range");
    }
    const std::vector<std::pair<int64_t, int64_t>> arcs =
        $self->GetSameVehicleClassArcs(from_index, to_index);
    std::vector<std::vector<int64_t>> result;
    result.reserve(arcs.size());
    for (const auto& arc : arcs) {
      result.push_back({arc.first, arc.second});
    }
    return result;
  }
}

// Model nested enums
%unignore Model::TransitEvaluatorSign;
%unignore Model::kTransitEvaluatorSignUnknown;
%unignore Model::kTransitEvaluatorSignPositiveOrZero;
%unignore Model::kTransitEvaluatorSignNegativeOrZero;
%unignore Model::PenaltyCostBehavior;
%unignore Model::PENALIZE_ONCE;
%unignore Model::PENALIZE_PER_INACTIVE;
%unignore Model::PickupAndDeliveryPolicy;
%unignore Model::PICKUP_AND_DELIVERY_FIFO;
%unignore Model::PICKUP_AND_DELIVERY_LIFO;
%unignore Model::PICKUP_AND_DELIVERY_NO_ORDER;
%unignore Model::VisitTypePolicy;
%unignore Model::TYPE_ADDED_TO_VEHICLE;
%unignore Model::ADDED_TYPE_REMOVED_FROM_VEHICLE;
%unignore Model::TYPE_ON_VEHICLE_UP_TO_VISIT;
%unignore Model::TYPE_SIMULTANEOUSLY_ADDED_AND_REMOVED;

// ModelVisitor
%unignore ModelVisitor;
%unignore ModelVisitor::kLightElement;
%unignore ModelVisitor::kLightElement2;
%unignore ModelVisitor::kRemoveValues;
%typemap(javaimports) ModelVisitor %{
// Types from ConstraintSolver
import com.google.ortools.constraintsolver.BaseObject;
%}

// RoutingDimension
%unignore Dimension;
// Map transit callback to Java @FunctionalInterface types.
// This replaces the RoutingTransitCallback[1-2] in the Java proxy class
%typemap(javaimports) Dimension %{
// Types from ConstraintSolver
import com.google.ortools.constraintsolver.IntVar;
import com.google.ortools.constraintsolver.IntervalVar;
import com.google.ortools.constraintsolver.LocalSearchOperator;
// Used to wrap Domain
import com.google.ortools.util.Domain;
// Used to wrap std::function<int64_t(int, int)>
// note: Java does not provide it, so we provide it.
import com.google.ortools.constraintsolver.IntIntToLongFunction;
// Used to wrap std::function<int64_t(int64_t from_index, int64_t to_index)> group_delay
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/LongBinaryOperator.html
import java.util.function.LongBinaryOperator;
%}
%ignore Dimension::FixedTransitVar;
%ignore Dimension::GetBreakDistanceDurationOfVehicle;
%ignore Dimension::GetBreakIntervalsOfVehicle;
%ignore Dimension::GetLocalOptimizerOffsetForVehicle;
%ignore Dimension::GetPostTravelEvaluatorOfVehicle;
%ignore Dimension::GetPreTravelEvaluatorOfVehicle;
%ignore Dimension::GetSlackCostCoefficientForVehicle;
%ignore Dimension::GetSpanCostCoefficientForVehicle;
%ignore Dimension::GetSpanUpperBoundForVehicle;
%ignore Dimension::VariableTransitVar;
%rename (addNodePrecedence) Dimension::AddNodePrecedence;
%rename (baseDimension) Dimension::base_dimension;
%rename (cumulVar) Dimension::CumulVar;
%rename (fixedTransits) Dimension::fixed_transits;
%rename (getBreakIntervalsOrderingOfVehicle) Dimension::GetBreakIntervalsOrderingOfVehicle;
%rename (getCumulVarMax) Dimension::GetCumulVarMax;
%rename (getCumulVarMin) Dimension::GetCumulVarMin;
%rename (getCumulVarSoftLowerBound) Dimension::GetCumulVarSoftLowerBound;
%rename (getCumulVarSoftLowerBoundCoefficient) Dimension::GetCumulVarSoftLowerBoundCoefficient;
%rename (getCumulVarSoftUpperBound) Dimension::GetCumulVarSoftUpperBound;
%rename (getCumulVarSoftUpperBoundCoefficient) Dimension::GetCumulVarSoftUpperBoundCoefficient;
%rename (getGlobalOptimizerOffset) Dimension::GetGlobalOptimizerOffset;
%rename (getGlobalSpanCostCoefficient) Dimension::global_span_cost_coefficient;
%rename (setSoftSpanUpperBoundForVehicle) Dimension::SetSoftSpanUpperBoundForVehicle;
%rename (hasSoftSpanUpperBounds) Dimension::HasSoftSpanUpperBounds;
%rename (getSoftSpanUpperBoundForVehicle) Dimension::GetSoftSpanUpperBoundForVehicle;
%rename (setQuadraticCostSoftSpanUpperBoundForVehicle) Dimension::SetQuadraticCostSoftSpanUpperBoundForVehicle;
%rename (hasQuadraticCostSoftSpanUpperBounds) Dimension::HasQuadraticCostSoftSpanUpperBounds;
%rename (getQuadraticCostSoftSpanUpperBoundForVehicle) Dimension::GetQuadraticCostSoftSpanUpperBoundForVehicle;
%rename (getTransitValue) Dimension::GetTransitValue;
%rename (getTransitValueFromClass) Dimension::GetTransitValueFromClass;
%rename (hasBreakConstraints) Dimension::HasBreakConstraints;
%rename (hasCumulVarSoftLowerBound) Dimension::HasCumulVarSoftLowerBound;
%rename (hasCumulVarSoftLowerBounds) Dimension::HasCumulVarSoftLowerBounds;
%rename (hasCumulVarSoftUpperBound) Dimension::HasCumulVarSoftUpperBound;
%rename (hasCumulVarSoftUpperBounds) Dimension::HasCumulVarSoftUpperBounds;
%rename (hasPickupToDeliveryLimits) Dimension::HasPickupToDeliveryLimits;
%rename (initializeBreaks) Dimension::InitializeBreaks;
%rename (setBreakDistanceDurationOfVehicle) Dimension::SetBreakDistanceDurationOfVehicle;
%rename (setBreakIntervalsOfVehicle) Dimension::SetBreakIntervalsOfVehicle;
%rename (setBreakIntervalsOrderingOfVehicle) Dimension::SetBreakIntervalsOrderingOfVehicle;
%rename (setCumulVarDomain) Dimension::SetCumulVarDomain;
%rename (setCumulVarRange) Dimension::SetCumulVarRange;
%rename (setCumulVarSoftLowerBound) Dimension::SetCumulVarSoftLowerBound;
%rename (setCumulVarSoftUpperBound) Dimension::SetCumulVarSoftUpperBound;
%rename (setGlobalSpanCostCoefficient) Dimension::SetGlobalSpanCostCoefficient;
%rename (setPickupToDeliveryLimitFunctionForPair) Dimension::SetPickupToDeliveryLimitFunctionForPair;
%rename (setSlackCostCoefficientForAllVehicles) Dimension::SetSlackCostCoefficientForAllVehicles;
%rename (setSlackCostCoefficientForVehicle) Dimension::SetSlackCostCoefficientForVehicle;
%rename (setSpanCostCoefficientForAllVehicles) Dimension::SetSpanCostCoefficientForAllVehicles;
%rename (setSpanCostCoefficientForVehicle) Dimension::SetSpanCostCoefficientForVehicle;
%rename (setSpanUpperBoundForVehicle) Dimension::SetSpanUpperBoundForVehicle;
%rename (shortestTransitionSlack) Dimension::ShortestTransitionSlack;
%rename (slackVar) Dimension::SlackVar;
%rename (transitVar) Dimension::TransitVar;
%rename (variableTransits) Dimension::variable_transits;
%unignore Dimension::cumuls;
%unignore Dimension::index;
%unignore Dimension::model;
%unignore Dimension::name;
%unignore Dimension::slacks;
%unignore Dimension::transits;
%unignore Dimension::fixedTransitVar;
%unignore Dimension::variableTransitVar;
%unignore Dimension::getBreakIntervalsOfVehicle;
%unignore Dimension::getBreakDistanceDurationOfVehicle;
%unignore Dimension::getPreTravelEvaluatorOfVehicle;
%unignore Dimension::getPostTravelEvaluatorOfVehicle;
%unignore Dimension::getSpanUpperBoundForVehicle;
%unignore Dimension::getSpanCostCoefficientForVehicle;
%unignore Dimension::getSlackCostCoefficientForVehicle;
%unignore Dimension::getLocalOptimizerOffsetForVehicle;
%extend Dimension {
  operations_research::IntVar* fixedTransitVar(int64_t index) const {
    if (index < 0 ||
        index >= static_cast<int64_t>($self->fixed_transits().size())) {
      throw std::out_of_range("index out of range");
    }
    return $self->FixedTransitVar(index);
  }
  operations_research::IntVar* variableTransitVar(int64_t index) const {
    if ($self->variable_transits().empty()) {
      throw ::RoutingIllegalStateError("dimension has no variable transits");
    }
    if (index < 0 ||
        index >= static_cast<int64_t>($self->variable_transits().size())) {
      throw std::out_of_range("index out of range");
    }
    return $self->VariableTransitVar(index);
  }
  const std::vector<operations_research::IntervalVar*>&
  getBreakIntervalsOfVehicle(int vehicle) const {
    if (!$self->HasBreakConstraints()) {
      throw ::RoutingIllegalStateError("break constraints are not initialized");
    }
    ::CheckVehicleIndex(*$self->model(), vehicle);
    return $self->GetBreakIntervalsOfVehicle(vehicle);
  }
  std::vector<std::vector<int64_t>> getBreakDistanceDurationOfVehicle(
      int vehicle) const {
    if (!$self->HasBreakConstraints()) {
      throw ::RoutingIllegalStateError("break constraints are not initialized");
    }
    ::CheckVehicleIndex(*$self->model(), vehicle);
    const std::vector<std::pair<int64_t, int64_t>>& pairs =
        $self->GetBreakDistanceDurationOfVehicle(vehicle);
    std::vector<std::vector<int64_t>> result;
    result.reserve(pairs.size());
    for (const auto& p : pairs) {
      result.push_back({p.first, p.second});
    }
    return result;
  }
  int getPreTravelEvaluatorOfVehicle(int vehicle) const {
    if (!$self->HasBreakConstraints()) {
      throw ::RoutingIllegalStateError("break constraints are not initialized");
    }
    ::CheckVehicleIndex(*$self->model(), vehicle);
    return $self->GetPreTravelEvaluatorOfVehicle(vehicle);
  }
  int getPostTravelEvaluatorOfVehicle(int vehicle) const {
    if (!$self->HasBreakConstraints()) {
      throw ::RoutingIllegalStateError("break constraints are not initialized");
    }
    ::CheckVehicleIndex(*$self->model(), vehicle);
    return $self->GetPostTravelEvaluatorOfVehicle(vehicle);
  }
  int64_t getSpanUpperBoundForVehicle(int vehicle) const {
    ::CheckVehicleIndex(*$self->model(), vehicle);
    return $self->GetSpanUpperBoundForVehicle(vehicle);
  }
  int64_t getSpanCostCoefficientForVehicle(int vehicle) const {
    ::CheckVehicleIndex(*$self->model(), vehicle);
    return $self->GetSpanCostCoefficientForVehicle(vehicle);
  }
  int64_t getSlackCostCoefficientForVehicle(int vehicle) const {
    ::CheckVehicleIndex(*$self->model(), vehicle);
    return $self->GetSlackCostCoefficientForVehicle(vehicle);
  }
  int64_t getLocalOptimizerOffsetForVehicle(int vehicle) const {
    ::CheckVehicleIndex(*$self->model(), vehicle);
    return $self->GetLocalOptimizerOffsetForVehicle(vehicle);
  }
}
// Dimension nested enum
%unignore Dimension::BreakIntervalsOrdering;
%unignore Dimension::kUnordered;
%unignore Dimension::kOrdered;

// RoutingFilteredDecisionBuilder
%unignore RoutingFilteredDecisionBuilder;
%rename (getEndChainStart) RoutingFilteredDecisionBuilder::GetEndChainStart;
%rename (getStartChainEnd) RoutingFilteredDecisionBuilder::GetStartChainEnd;
%rename (initializeRoutes) RoutingFilteredDecisionBuilder::InitializeRoutes;
%rename (makeDisjunctionNodesUnperformed) RoutingFilteredDecisionBuilder::MakeDisjunctionNodesUnperformed;
%rename (makeUnassignedNodesUnperformed) RoutingFilteredDecisionBuilder::MakeUnassignedNodesUnperformed;

// TypeRegulationsChecker
%unignore TypeRegulationsChecker;
%ignore TypeRegulationsChecker::CheckVehicle;

%unignore TypeIncompatibilityChecker;
%unignore TypeIncompatibilityChecker::TypeIncompatibilityChecker;

%unignore TypeRequirementChecker;
%unignore TypeRequirementChecker::TypeRequirementChecker;

%unignore TypeRegulationsConstraint;
%unignore TypeRegulationsConstraint::TypeRegulationsConstraint;
%rename (post) TypeRegulationsConstraint::Post;
%rename (initialPropagate) TypeRegulationsConstraint::InitialPropagate;
%typemap(javaimports) TypeRegulationsConstraint %{
// Types from ConstraintSolver
import com.google.ortools.constraintsolver.Constraint;
%}

// SimpleBoundCosts
%unignore BoundCost;
%unignore BoundCost::BoundCost;
%unignore BoundCost::bound;
%unignore BoundCost::cost;

%unignore SimpleBoundCosts;
%unignore SimpleBoundCosts::SimpleBoundCosts;
%ignore SimpleBoundCosts::bound_cost;
%unignore SimpleBoundCosts::getBoundCost;
%rename (getSize) SimpleBoundCosts::Size;
%extend SimpleBoundCosts {
  operations_research::routing::BoundCost getBoundCost(int element) {
    if (element < 0 || element >= $self->Size()) {
      throw std::out_of_range("element index out of range");
    }
    return static_cast<const operations_research::routing::SimpleBoundCosts*>(
               $self)
        ->bound_cost(element);
  }
}

// Free functions in routing.h
%ignore SolveModelWithSat;

}  // namespace operations_research::routing

// Generic rename rules.
%rename (buildSolution) *::BuildSolution;

%include "ortools/routing/routing.h"
%unignoreall

%inline %{
namespace operations_research::routing {
bool solveModelWithSat(
    operations_research::routing::Model* model,
    operations_research::routing::SearchStats* search_stats,
    const operations_research::routing::RoutingSearchParameters& search_parameters,
    const operations_research::Assignment* initial_solution,
    operations_research::Assignment* solution) {
  if (model == nullptr) {
    throw ::RoutingNullPointerError("model must not be null");
  }
  if (solution == nullptr) {
    throw ::RoutingNullPointerError("solution must not be null");
  }
  ::CheckModelClosed(*model, "solveModelWithSat");
  if (solution->solver() != model->solver()) {
    throw std::invalid_argument("solution does not belong to model's solver");
  }
  if (initial_solution != nullptr &&
      initial_solution->solver() != model->solver()) {
    throw std::invalid_argument(
        "initial_solution does not belong to model's solver");
  }
  return operations_research::routing::SolveModelWithSat(
      model, search_stats, search_parameters, initial_solution, solution);
}
}  // namespace operations_research::routing
%}

%exception;
%clear const operations_research::routing::Model* routing_model;
%clear int num_bounds;
