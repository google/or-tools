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

%{
#include <cstdint>
#include <string>
#include <vector>
%}

%include "typemaps.i"
%include "stdint.i"
%include "std_string.i"

// absl does not export their SWIG support.
#define ABSL_DEPRECATED(msg)
#define ABSL_MUST_USE_RESULT

#if defined(SWIGJAVA)
// swig/java/typenames.i and swig/java/java.swg typemap C++ 'long int' as Java 'int'
// but in C++ 'int64_t' is defined as "long int" and we have
// overload functions int/int64_t in routing...
// So we need to force C++ 'long int' to map to Java 'long' instead of 'int' reusing the
// typemap for C++ `long long`
// note: there is no `ulong` in java so we map both on Java `long` type.
#if defined(SWIGWORDSIZE64)
%define PRIMITIVE_TYPEMAP(NEW_TYPE, TYPE)
%clear NEW_TYPE;
%clear NEW_TYPE *;
%clear NEW_TYPE &;
%clear const NEW_TYPE &;
%apply TYPE { NEW_TYPE };
%apply TYPE * { NEW_TYPE * };
%apply TYPE & { NEW_TYPE & };
%apply const TYPE & { const NEW_TYPE & };
%enddef // PRIMITIVE_TYPEMAP
PRIMITIVE_TYPEMAP(long int, long long);
PRIMITIVE_TYPEMAP(unsigned long int, long long);
#undef PRIMITIVE_TYPEMAP
#endif // defined(SWIGWORDSIZE64)

// Return std::vector<std::string> as java.util.List<String>.
%typemap(jni) std::vector<std::string> "jobject"
%typemap(jtype) std::vector<std::string> "java.util.List<String>"
%typemap(jstype) std::vector<std::string> "java.util.List<String>"
%typemap(javaout) std::vector<std::string> {
  return $jnicall;
}
%typemap(out) std::vector<std::string> %{
  const std::vector<std::string>& vec = $1;
  jclass list_class = jenv->FindClass("java/util/ArrayList");
  if (list_class == nullptr) return $null;
  jmethodID list_ctor_id = jenv->GetMethodID(list_class, "<init>", "()V");
  if (list_ctor_id == nullptr) {
    jenv->DeleteLocalRef(list_class);
    return $null;
  }
  jmethodID list_add_id =
      jenv->GetMethodID(list_class, "add", "(Ljava/lang/Object;)Z");
  if (list_add_id == nullptr) {
    jenv->DeleteLocalRef(list_class);
    return $null;
  }
  jobject java_list = jenv->NewObject(list_class, list_ctor_id);
  if (java_list == nullptr) {
    jenv->DeleteLocalRef(list_class);
    return $null;
  }
  for (const std::string& str : vec) {
    jstring elem = jenv->NewStringUTF(str.c_str());
    if (elem == nullptr) {
      jenv->DeleteLocalRef(java_list);
      jenv->DeleteLocalRef(list_class);
      return $null;
    }
    jenv->CallBooleanMethod(java_list, list_add_id, elem);
    jenv->DeleteLocalRef(elem);
    if (jenv->ExceptionCheck()) {
      jenv->DeleteLocalRef(java_list);
      jenv->DeleteLocalRef(list_class);
      return $null;
    }
  }
  jenv->DeleteLocalRef(list_class);
  $result = java_list;
%}

#endif // defined(SWIGJAVA)


#if defined(SWIGCSHARP)
// same issue in csharp see csharp/typenames.i and csharp/csharp.swg
// note: csharp provide `long` and `ulong` primitive types.
#if defined(SWIGWORDSIZE64)
%define PRIMITIVE_TYPEMAP(NEW_TYPE, TYPE)
%clear NEW_TYPE;
%clear NEW_TYPE *;
%clear NEW_TYPE &;
%clear const NEW_TYPE &;
%apply TYPE { NEW_TYPE };
%apply TYPE * { NEW_TYPE * };
%apply TYPE & { NEW_TYPE & };
%apply const TYPE & { const NEW_TYPE & };
%enddef // PRIMITIVE_TYPEMAP
PRIMITIVE_TYPEMAP(long int, long long);
PRIMITIVE_TYPEMAP(unsigned long int, unsigned long long);
#undef PRIMITIVE_TYPEMAP
#endif // defined(SWIGWORDSIZE64)

%include "exception.i"
%include "std_common.i"
%include "std_pair.i"

#endif // defined(SWIGCSHARP)

// SWIG macros for explicit API declaration.
// Usage:
//
// %ignoreall
// %unignore SomeName;   // namespace / class / method
// %include "somelib.h"
// %unignoreall  // mandatory closing "bracket"
%define %ignoreall %ignore ""; %enddef
%define %unignore %rename("%s") %enddef
%define %unignoreall %rename("%s") ""; %enddef
