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

#include <array>
#include <memory>
#include <utility>

namespace lrvx
{

namespace py = pybind11;

// A Python object handed to one call after another for as long as nobody keeps
// it. A strategy that stores the trade it was given finds it unchanged later,
// because the next call gets another object.
template <typename T>
class ReusableArgument
{
 public:
  class Use
  {
   public:
    Use(ReusableArgument& slot, T&& value)
        : _slot(slot),
          _object(std::move(slot._idle)),
          _value(slot._value)
    {
      if (_object)
      {
        *_value = std::move(value);
        return;
      }
      auto made = std::make_unique<T>(std::move(value));
      _value = made.get();
      _object = py::cast(std::move(made));
    }
    ~Use()
    {
      const auto* instance = reinterpret_cast<const py::detail::instance*>(_object.ptr());
      if (_object.ref_count() == 1 && instance->weakrefs == nullptr)
      {
        _slot._idle = std::move(_object);
        _slot._value = _value;
      }
    }
    Use(const Use&) = delete;
    Use& operator=(const Use&) = delete;

    PyObject* ptr() const { return _object.ptr(); }

   private:
    ReusableArgument& _slot;
    py::object _object;
    T* _value;
  };

 private:
  // Empty while a call has the object, so a call made inside it gets its own.
  py::object _idle;
  T* _value{nullptr};
};

// The code of the Python function running right now, null outside of Python.
inline py::object runningCode()
{
  PyFrameObject* frame = PyThreadState_GetFrame(PyThreadState_Get());
  if (frame == nullptr)
  {
    return {};
  }
  PyCodeObject* code = PyFrame_GetCode(frame);
  Py_DECREF(frame);
  return py::reinterpret_steal<py::object>(reinterpret_cast<PyObject*>(code));
}

// Whether the Python function running right now is called `name`, whatever it
// was called on.
inline bool insideFunction(PyObject* name)
{
  const py::object code = runningCode();
  if (!code)
  {
    return false;
  }
  PyObject* running = reinterpret_cast<PyCodeObject*>(code.ptr())->co_name;
  return running == name || PyUnicode_Compare(running, name) == 0;
}

// Whether the Python function running right now is `name` called on `self`. A
// handler that calls super().on_trade(...) comes back to where it was called
// from, and must not be entered again.
inline bool insideMethod(py::handle self, const char* name)
{
  const py::object code = runningCode();
  if (!code)
  {
    return false;
  }
  const auto* function = reinterpret_cast<const PyCodeObject*>(code.ptr());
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
  const py::function handler = self.attr(name);
  if (handler.is_cpp_function() || insideMethod(self, name))
  {
    return;
  }
  handler(args...);
}

// The same as callHandler for a call made once per event: the name is a Python
// string already, and the objects of the arguments are used again.
template <typename... Uses>
void callMethod(PyObject* self, PyObject* name, const Uses&... args)
{
  const auto handler = py::reinterpret_steal<py::function>(PyObject_GetAttr(self, name));
  if (!handler)
  {
    throw py::error_already_set();
  }
  if (handler.is_cpp_function())
  {
    return;
  }
  // The callee may write to the first element, see
  // PY_VECTORCALL_ARGUMENTS_OFFSET.
  std::array<PyObject*, sizeof...(args) + 1> argv{nullptr, args.ptr()...};
  const auto result = py::reinterpret_steal<py::object>(PyObject_Vectorcall(
      handler.ptr(), argv.data() + 1, sizeof...(args) | PY_VECTORCALL_ARGUMENTS_OFFSET, nullptr));
  if (!result)
  {
    throw py::error_already_set();
  }
}

}  // namespace lrvx
