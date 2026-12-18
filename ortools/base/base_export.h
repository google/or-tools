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

#ifndef ORTOOLS_BASE_BASE_EXPORT_H_
#define ORTOOLS_BASE_BASE_EXPORT_H_

// Annoying stuff for windows -- makes sure clients can import these functions
#if defined(_MSC_VER) && defined(OR_BUILD_DLL)
#if defined(OR_EXPORT)
#define OR_DLL __declspec(dllexport)
#else
#define OR_DLL __declspec(dllimport)
#endif  // defined(OR_EXPORT)

#if defined(OR_ROUTING_EXPORT)
#define OR_ROUTING_DLL __declspec(dllexport)
#else
#define OR_ROUTING_DLL __declspec(dllimport)
#endif  // defined(OR_ROUTING_EXPORT)

#if defined(OR_MATH_OPT_EXPORT)
#define OR_MATH_OPT_DLL __declspec(dllexport)
#else
#define OR_MATH_OPT_DLL __declspec(dllimport)
#endif  // defined(OR_MATH_OPT_EXPORT)
#endif  // defined(_MSC_VER) && defined(OR_BUILD_DLL)

#ifndef OR_DLL
#define OR_DLL
#endif
#ifndef OR_ROUTING_DLL
#define OR_ROUTING_DLL
#endif
#ifndef OR_MATH_OPT_DLL
#define OR_MATH_OPT_DLL
#endif

#endif  // ORTOOLS_BASE_BASE_EXPORT_H_
