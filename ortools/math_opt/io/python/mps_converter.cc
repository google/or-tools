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

#include "ortools/math_opt/io/mps_converter.h"

#include <pybind11/functional.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include "pybind11/attr.h"
#include "pybind11/cast.h"
#include "pybind11/gil.h"
#include "pybind11_abseil/import_status_module.h"
#include "pybind11_abseil/status_casters.h"  // IWYU pragma: keep
#include "pybind11_protobuf/native_proto_caster.h"

namespace operations_research {
namespace math_opt {

namespace py = ::pybind11;

PYBIND11_MODULE(mps_converter, m, py::mod_gil_not_used()) {
  pybind11_protobuf::ImportNativeProtoCasters();
  pybind11::google::ImportStatusModule();

  m.def("model_proto_to_mps", &ModelProtoToMps,
        py::call_guard<py::gil_scoped_release>(), py::arg("model"),
        "Returns the model in MPS format.");
  m.def("mps_to_model_proto", &MpsToModelProto,
        py::call_guard<py::gil_scoped_release>(), py::arg("mps_data"),
        "Converts a string with the contents of an MPS file into a "
        "ModelProto.\n\n"
        "The parameter should not be modified until this function returns "
        "(e.g. when using bytearray).");
}

}  // namespace math_opt
}  // namespace operations_research
