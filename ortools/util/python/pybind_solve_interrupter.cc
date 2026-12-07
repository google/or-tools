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

#include <pybind11/functional.h>
#include <pybind11/gil.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <memory>

#include "ortools/util/python/py_solve_interrupter.h"

namespace operations_research {

namespace py = ::pybind11;

PYBIND11_MODULE(pybind_solve_interrupter, m, py::mod_gil_not_used()) {
  // Methods that acquire C++ mutexes or may invoke/destroy Python interruption
  // callbacks release the GIL (and detach the thread state in free-threaded
  // builds) to avoid deadlocks with Python callbacks and Stop-The-World pauses.
  py::class_<PySolveInterrupter, std::shared_ptr<PySolveInterrupter>>(
      m, "PySolveInterrupter")
      .def(py::init())
      .def("interrupt", &PySolveInterrupter::Interrupt,
           py::call_guard<py::gil_scoped_release>())
      .def_property_readonly("interrupted", &PySolveInterrupter::IsInterrupted)
      .def("add_trigger_target", &PySolveInterrupter::AddTriggerTarget,
           py::arg("target"), py::call_guard<py::gil_scoped_release>())
      .def("remove_trigger_target", &PySolveInterrupter::RemoveTriggerTarget,
           py::arg("target"), py::call_guard<py::gil_scoped_release>())
      .def("add_interruption_callback",
           &PySolveInterrupter::AddInterruptionCallback, py::arg("callback"),
           py::call_guard<py::gil_scoped_release>())
      .def("remove_interruption_callback",
           &PySolveInterrupter::RemoveInterruptionCallback,
           py::arg("callback_id"), py::call_guard<py::gil_scoped_release>());
}

}  // namespace operations_research
