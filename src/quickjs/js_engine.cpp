#include "js_engine.h"
#include "js_cstring.h"

#include <cassert>
#include <fstream>
#include <iostream>
#include <sstream>
#include <utility>

namespace lrvx
{

LrvxJsEngine::LrvxJsEngine(size_t memoryLimitBytes, size_t maxStackSizeBytes)
    : _ownerThreadId(std::this_thread::get_id())
{
  _rt = JS_NewRuntime();
  if (memoryLimitBytes > 0)
  {
    JS_SetMemoryLimit(_rt, memoryLimitBytes);
  }
  if (maxStackSizeBytes > 0)
  {
    JS_SetMaxStackSize(_rt, maxStackSizeBytes);
  }
  JS_SetInterruptHandler(_rt, &LrvxJsEngine::interruptHandlerTrampoline, this);
  JS_SetHostPromiseRejectionTracker(_rt, &LrvxJsEngine::rejectionTrackerTrampoline, this);
  _ctx = JS_NewContext(_rt);
}

LrvxJsEngine::~LrvxJsEngine()
{
  // Teardown must happen on the owner thread too: finalizers and JS_RunGC
  // are entries into the runtime like any other.
  checkOwnerThread("~LrvxJsEngine");
  JS_SetHostPromiseRejectionTracker(_rt, nullptr, nullptr);
  for (const Rejection& r : _rejections)
  {
    JS_FreeValue(_ctx, r.promise);
    JS_FreeValue(_ctx, r.reason);
  }
  if (_ctx)
  {
    JS_FreeContext(_ctx);
  }
  if (_rt)
  {
    JS_FreeRuntime(_rt);
  }
}

void LrvxJsEngine::rebindOwnerThread()
{
  _ownerThreadId = std::this_thread::get_id();
}

bool LrvxJsEngine::checkOwnerThread(const char* where) const
{
  if (std::this_thread::get_id() == _ownerThreadId)
  {
    return true;
  }
#ifndef NDEBUG
  std::cerr << "[lrvx-js] FATAL: " << where
            << " entered this JSRuntime from a thread that does not own it. "
               "A JSRuntime may only be used from one thread; see "
               "docs/bindings/javascript.md#threads."
            << std::endl;
  assert(false && "LrvxJsEngine entered from a non-owning thread");
  return false;
#else
  std::cerr << "[lrvx-js] refusing " << where
            << ": called from a thread that does not own this JSRuntime" << std::endl;
  return false;
#endif
}

bool LrvxJsEngine::eval(const std::string& code, const std::string& filename)
{
  if (!checkOwnerThread("LrvxJsEngine::eval"))
  {
    return false;
  }
  JSValue val = JS_Eval(_ctx, code.c_str(), code.size(), filename.c_str(), JS_EVAL_TYPE_GLOBAL);
  if (JS_IsException(val))
  {
    return false;
  }
  JS_FreeValue(_ctx, val);
  return true;
}

bool LrvxJsEngine::loadFile(const std::string& path)
{
  if (!checkOwnerThread("LrvxJsEngine::loadFile"))
  {
    return false;
  }
  std::ifstream file(path);
  if (!file.is_open())
  {
    return false;
  }
  std::stringstream buf;
  buf << file.rdbuf();
  return eval(buf.str(), path);
}

std::string LrvxJsEngine::getErrorMessage()
{
  if (!checkOwnerThread("LrvxJsEngine::getErrorMessage"))
  {
    return "unknown error (wrong thread)";
  }

  // JS_GetException() on a context with nothing pending returns JS_NULL.
  // Reading a "stack" property off that would itself throw a fresh
  // TypeError and leave it pending for the next caller to trip over.
  JSValue exception = JS_GetException(_ctx);
  if (JS_IsNull(exception) || JS_IsUndefined(exception))
  {
    JS_FreeValue(_ctx, exception);
    return "(no pending exception)";
  }
  std::string result = describe(exception);
  JS_FreeValue(_ctx, exception);
  return result;
}

std::string LrvxJsEngine::describe(JSValueConst value)
{
  lrvx::JsCString msg(_ctx, value);
  std::string result = msg ? msg : "unknown error";

  JSValue stack = JS_IsObject(value) ? JS_GetPropertyStr(_ctx, value, "stack") : JS_UNDEFINED;
  if (!JS_IsUndefined(stack) && !JS_IsException(stack))
  {
    lrvx::JsCString stackStr(_ctx, stack);
    if (stackStr)
    {
      result += "\n";
      result += stackStr;
    }
  }
  JS_FreeValue(_ctx, stack);
  // Reading the value can throw too; leave nothing pending.
  JS_FreeValue(_ctx, JS_GetException(_ctx));
  return result;
}

JSValue LrvxJsEngine::getGlobalProperty(const char* name) const
{
  if (!checkOwnerThread("LrvxJsEngine::getGlobalProperty"))
  {
    return JS_UNDEFINED;
  }
  JSValue global = JS_GetGlobalObject(_ctx);
  JSValue val = JS_GetPropertyStr(_ctx, global, name);
  JS_FreeValue(_ctx, global);
  return val;
}

bool LrvxJsEngine::setGlobalProperty(const char* name, JSValue val)
{
  if (!checkOwnerThread("LrvxJsEngine::setGlobalProperty"))
  {
    JS_FreeValue(_ctx, val);
    return false;
  }
  JSValue global = JS_GetGlobalObject(_ctx);
  int ret = JS_SetPropertyStr(_ctx, global, name, val);
  JS_FreeValue(_ctx, global);
  return ret >= 0;
}

void LrvxJsEngine::beginWork()
{
  _workStarted = std::chrono::steady_clock::now();
  _workInProgress = _interruptBudget.count() > 0;
}

int LrvxJsEngine::interruptHandlerTrampoline(JSRuntime*, void* opaque)
{
  return static_cast<LrvxJsEngine*>(opaque)->handleInterrupt();
}

int LrvxJsEngine::handleInterrupt()
{
  if (!_workInProgress)
  {
    return 0;
  }
  auto elapsed = std::chrono::steady_clock::now() - _workStarted;
  if (elapsed > _interruptBudget)
  {
    // 1 asks QuickJS to throw and unwind at the next opportunity. A
    // runaway `while (true) {}` inside a strategy callback used to be
    // recoverable only with SIGKILL; this turns it into a catchable
    // exception delivered back through the normal onTrade/onBar error path.
    return 1;
  }
  return 0;
}

int LrvxJsEngine::pumpPendingJobs(int maxIterations)
{
  if (!checkOwnerThread("LrvxJsEngine::pumpPendingJobs"))
  {
    return 0;
  }
  int ran = 0;
  JSContext* jobCtx = nullptr;
  while (ran < maxIterations && JS_IsJobPending(_rt))
  {
    int rc = JS_ExecutePendingJob(_rt, &jobCtx);
    if (rc < 0)
    {
      // The job itself failed. Report it the same way a synchronous callback
      // error is reported and keep draining the rest of the queue.
      reportException("Error in a pending job");
    }
    else if (rc == 0)
    {
      break;
    }
    ++ran;
  }
  if (!JS_IsJobPending(_rt))
  {
    reportUnhandledRejections();
  }
  return ran;
}

void LrvxJsEngine::reportException(const std::string& where)
{
  ++_errorCount;
  std::cerr << "[lrvx-js] " << where << ": " << getErrorMessage() << std::endl;
}

void LrvxJsEngine::rejectionTrackerTrampoline(JSContext* ctx, JSValueConst promise,
                                              JSValueConst reason, JS_BOOL isHandled,
                                              void* opaque)
{
  auto& rejections = static_cast<LrvxJsEngine*>(opaque)->_rejections;
  if (!isHandled)
  {
    rejections.push_back({JS_DupValue(ctx, promise), JS_DupValue(ctx, reason)});
    return;
  }
  // A handler was attached after the rejection.
  for (auto it = rejections.begin(); it != rejections.end(); ++it)
  {
    if (JS_VALUE_GET_PTR(it->promise) == JS_VALUE_GET_PTR(promise))
    {
      const Rejection r = *it;
      rejections.erase(it);
      JS_FreeValue(ctx, r.promise);
      JS_FreeValue(ctx, r.reason);
      return;
    }
  }
}

void LrvxJsEngine::reportUnhandledRejections()
{
  // Building a message can run script code, which can reject again.
  const std::vector<Rejection> rejections = std::exchange(_rejections, {});
  for (const Rejection& r : rejections)
  {
    ++_errorCount;
    std::cerr << "[lrvx-js] Unhandled promise rejection: " << describe(r.reason) << std::endl;
    JS_FreeValue(_ctx, r.promise);
    JS_FreeValue(_ctx, r.reason);
  }
}

}  // namespace lrvx
