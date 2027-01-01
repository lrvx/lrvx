/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2027 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// python/stack_guard.h
//
// An on_fill that sends an order is called for the next fill before it has
// returned. Python ends such a chain after 1000 calls, but each of them takes
// about 10 KB of the C stack here, and the 8 MB of a thread may be full before.

#pragma once

#include <pybind11/pybind11.h>

#include <algorithm>
#include <cstdint>

#if defined(_WIN32)
#include <intrin.h>
// As in <windows.h>, whose macros take names that the engine uses.
extern "C" __declspec(dllimport) void __stdcall GetCurrentThreadStackLimits(unsigned __int64* low,
                                                                            unsigned __int64* high);
#else
#include <pthread.h>
#endif

namespace lrvx
{

// The end of the stack of this thread, which grows down to `low`. A call into
// Python that starts below `enough` is refused. Where the system does not tell,
// both are 0: musl knows only the part of the main stack that is in use.
struct StackEnd
{
  uintptr_t low{0};
  uintptr_t enough{0};

  StackEnd()
  {
    uintptr_t high = 0;
#if defined(_WIN32)
    unsigned __int64 from = 0;
    unsigned __int64 to = 0;
    GetCurrentThreadStackLimits(&from, &to);
    low = from;
    high = to;
#elif defined(__APPLE__)
    high = reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(pthread_self()));
    low = high - pthread_get_stacksize_np(pthread_self());
#elif defined(__GLIBC__)
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0)
    {
      void* base = nullptr;
      size_t size = 0;
      if (pthread_attr_getstack(&attr, &base, &size) == 0)
      {
        low = reinterpret_cast<uintptr_t>(base);
        high = low + size;
      }
      pthread_attr_destroy(&attr);
    }
#endif
    // What the callback and the report of its exception need.
    enough = low + std::min<uintptr_t>((high - low) / 8, 128 * 1024);
  }
};

// Raises RecursionError in Python when the stack is nearly full. A stack that
// is not the thread's own, as of a fiber, is not checked.
inline void checkStack()
{
  static thread_local const StackEnd end;
#if defined(_MSC_VER)
  const auto here = reinterpret_cast<uintptr_t>(_AddressOfReturnAddress());
#else
  const auto here = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
#endif
  if (here >= end.low && here < end.enough)
  {
    PyErr_SetString(PyExc_RecursionError,
                    "the callbacks call each other until the stack of the thread is full");
    throw pybind11::error_already_set();
  }
}

}  // namespace lrvx
