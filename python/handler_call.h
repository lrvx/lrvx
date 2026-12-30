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
// Calling what a Python strategy or hook defines. PYBIND11_OVERRIDE does the
// same, with two differences that lose calls:
// - Once it has not found a method it never looks for it again in any object of
//   that class, so one assigned later is not called. Nothing is remembered here.
// - It takes a call made while the method runs for super().on_fill(...), and
//   goes to the base class. But an on_fill that sends an order is called for the
//   next fill before it has returned. Here the caller is always the engine, so
//   the method is always called, and super() gets to the base class directly.
//
// Everything here runs with the GIL held.

#pragma once

#include <pybind11/pybind11.h>

#include <array>
#include <memory>
#include <type_traits>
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

// Whether `method`, looked up in `self`, is the one of the lrvx class.
inline bool isOfBaseClass(py::handle method, PyObject* self)
{
  return PyMethod_Check(method.ptr()) && PyMethod_GET_SELF(method.ptr()) == self &&
         PyCFunction_Check(PyMethod_GET_FUNCTION(method.ptr()));
}

// Calls the handler `name` that `self` has now: a method of its class or a
// function assigned to it. Does nothing when there is only the empty one of
// the base class. The name is a Python string already, and the objects of the
// arguments are used again, because this is done once per event.
template <typename... Uses>
void callMethod(PyObject* self, PyObject* name, const Uses&... args)
{
  const auto handler = py::reinterpret_steal<py::function>(PyObject_GetAttr(self, name));
  if (!handler)
  {
    throw py::error_already_set();
  }
  if (isOfBaseClass(handler, self))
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

// Calls the method `name` of a hook. One that answers nothing is not called
// when there is only the empty one of the base class.
template <typename R = void, typename Hook, typename... Args>
R callHook(const std::shared_ptr<Hook>& hook, const char* name, Args&&... args)
{
  const py::object self = py::cast(hook);
  const py::function method = self.attr(name);
  if constexpr (std::is_void_v<R>)
  {
    if (!isOfBaseClass(method, self.ptr()))
    {
      method(std::forward<Args>(args)...);
    }
  }
  else
  {
    return method(std::forward<Args>(args)...).template cast<R>();
  }
}

// Whether the hook has a method `name` of its own.
template <typename Hook>
bool definesHook(const std::shared_ptr<Hook>& hook, const char* name)
{
  const py::object self = py::cast(hook);
  return !isOfBaseClass(self.attr(name), self.ptr());
}

}  // namespace lrvx
