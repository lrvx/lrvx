/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// python/handler_call.h
//
// Calling a handler that a Python strategy defines. PYBIND11_OVERRIDE does the
// same, but once it has not found a handler it never looks for it again in any
// object of that class, so a handler assigned later is not called. Nothing is
// remembered here.
//
// Everything here runs with the GIL held.

#pragma once

#include <pybind11/pybind11.h>

namespace lrvx
{

namespace py = pybind11;

// Whether the Python function running right now is `name` called on `self`. A
// handler that calls super().on_trade(...) comes back to where it was called
// from, and must not be entered again.
inline bool insideMethod(py::handle self, const char* name)
{
  PyFrameObject* running = PyThreadState_GetFrame(PyThreadState_Get());
  if (running == nullptr)
  {
    return false;
  }
  const auto frame = py::reinterpret_steal<py::object>(reinterpret_cast<PyObject*>(running));
  PyCodeObject* function = PyFrame_GetCode(running);
  const auto code = py::reinterpret_steal<py::object>(reinterpret_cast<PyObject*>(function));
  if (function->co_argcount == 0 ||
      PyUnicode_CompareWithASCIIString(function->co_name, name) != 0)
  {
    return false;
  }
#if PY_VERSION_HEX >= 0x030d0000
  const auto locals = py::reinterpret_steal<py::object>(PyEval_GetFrameLocals());
#else
  const auto locals = py::reinterpret_borrow<py::object>(PyEval_GetLocals());
#endif
  if (!locals)
  {
    throw py::error_already_set();
  }
  const py::tuple names = code.attr("co_varnames");
  return py::detail::dict_getitem(locals.ptr(), py::object(names[0]).ptr()) == self.ptr();
}

// Calls the handler `name` that `self` has now: a method of its class or a
// function assigned to it. Does nothing when there is only the empty one of
// the base class.
template <typename... Args>
void callHandler(py::handle self, const char* name, const Args&... args)
{
  const py::function handler = py::getattr(self, name, py::function());
  if (!handler || handler.is_cpp_function() || insideMethod(self, name))
  {
    return;
  }
  handler(args...);
}

}  // namespace lrvx
