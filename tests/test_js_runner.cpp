/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// lrvx_js_runner, run as a process: what it prints for a script and its exit code.

#include <gtest/gtest.h>

#ifndef _WIN32
#include <sys/wait.h>
#endif

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace
{

struct RunResult
{
  int exitCode{-1};
  std::string output;

  bool has(const std::string& text) const { return output.find(text) != std::string::npos; }
};

class JsRunnerTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    _root = std::filesystem::temp_directory_path() / (std::string("lrvx_js_runner_") + info->name());
    std::filesystem::remove_all(_root);
    std::filesystem::create_directories(_root);
  }
  void TearDown() override { std::filesystem::remove_all(_root); }

  RunResult run(const std::string& code) const
  {
    const auto script = _root / "script.js";
    const auto log = _root / "output.txt";
    std::ofstream(script) << code;
    std::string command = "\"" LRVX_JS_RUNNER_BIN "\" \"" + script.string() + "\" > \"" +
                          log.string() + "\" 2>&1";
#ifdef _WIN32
    // cmd.exe drops the first and the last quote of the line.
    command = "\"" + command + "\"";
#endif
    const int status = std::system(command.c_str());
    std::ifstream in(log);
    std::ostringstream text;
    text << in.rdbuf();
#ifdef _WIN32
    return {status, text.str()};
#else
    return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, text.str()};
#endif
  }

  // A strategy with this constructor code and these methods.
  RunResult runStrategy(const std::string& ctor, const std::string& methods) const
  {
    return run("class S extends Strategy { constructor() { super({ exchange: 'T', symbols: ['A'] }); " +
               ctor + " } " + methods + " }\nlrvx.register(new S());\n");
  }

  std::filesystem::path _root;
};

}  // namespace

TEST_F(JsRunnerTest, AScriptThatFinishesExitsWithZero)
{
  const auto r = run("console.error('ran');");
  EXPECT_EQ(r.exitCode, 0) << r.output;
  EXPECT_TRUE(r.has("ran")) << r.output;
}

TEST_F(JsRunnerTest, TheCodeAfterAnAwaitRuns)
{
  const auto r = run(R"(
    (async () => {
      for (let i = 0; i < 150000; ++i) { await null; }
      console.error('after');
    })();
  )");
  EXPECT_EQ(r.exitCode, 0) << r.output;
  EXPECT_TRUE(r.has("after")) << r.output;
}

TEST_F(JsRunnerTest, AnUnhandledRejectionIsPrintedWithItsStack)
{
  const auto r = run(R"(
    async function failing() {
      console.error('before');
      await null;
      console.error('after');
      throw new Error('lost');
    }
    failing();
  )");
  EXPECT_EQ(r.exitCode, 1) << r.output;
  EXPECT_TRUE(r.has("after")) << r.output;
  EXPECT_TRUE(r.has("Error: lost")) << r.output;
  EXPECT_TRUE(r.has("at failing")) << r.output;
}

TEST_F(JsRunnerTest, ARejectionWithoutAnErrorObjectCounts)
{
  const auto r = run("Promise.reject('plain'); Promise.reject();");
  EXPECT_EQ(r.exitCode, 1) << r.output;
  EXPECT_TRUE(r.has("rejection: plain")) << r.output;
  EXPECT_TRUE(r.has("rejection: undefined")) << r.output;
}

TEST_F(JsRunnerTest, AHandledRejectionIsNotAnError)
{
  const auto r = run(R"(
    const late = Promise.reject(new Error('caught late'));
    late.catch(() => console.error('late'));
    (async () => {
      try { await Promise.reject(new Error('caught')); } catch (e) { console.error('awaited'); }
    })();
  )");
  EXPECT_EQ(r.exitCode, 0) << r.output;
  EXPECT_TRUE(r.has("late")) << r.output;
  EXPECT_TRUE(r.has("awaited")) << r.output;
  EXPECT_FALSE(r.has("rejection")) << r.output;
}

TEST_F(JsRunnerTest, AnExceptionInTheScriptExitsWithOne)
{
  const auto r = run("throw new Error('at the top');");
  EXPECT_EQ(r.exitCode, 1) << r.output;
  EXPECT_TRUE(r.has("at the top")) << r.output;
}

TEST_F(JsRunnerTest, AStrategyThatFinishesExitsWithZero)
{
  const auto r = runStrategy("", "async onStart() { await null; console.error('started'); }");
  EXPECT_EQ(r.exitCode, 0) << r.output;
  EXPECT_TRUE(r.has("started")) << r.output;
}

TEST_F(JsRunnerTest, AnExceptionInTheConstructorExitsWithOne)
{
  const auto r = runStrategy("throw new Error('in ctor');", "");
  EXPECT_EQ(r.exitCode, 1) << r.output;
  EXPECT_TRUE(r.has("in ctor")) << r.output;
}

TEST_F(JsRunnerTest, AnExceptionInOnStartExitsWithOne)
{
  const auto r = runStrategy("", "onStart() { throw new Error('in start'); }");
  EXPECT_EQ(r.exitCode, 1) << r.output;
  EXPECT_TRUE(r.has("in start")) << r.output;
}

TEST_F(JsRunnerTest, ARejectionInOnStartExitsWithOne)
{
  const auto r = runStrategy("", "async onStart() { await null; throw new Error('later'); }");
  EXPECT_EQ(r.exitCode, 1) << r.output;
  EXPECT_TRUE(r.has("Error: later")) << r.output;
}

TEST_F(JsRunnerTest, ARejectionInOnStopExitsWithOne)
{
  const auto r = runStrategy("", "async onStop() { await null; throw new Error('at the end'); }");
  EXPECT_EQ(r.exitCode, 1) << r.output;
  EXPECT_TRUE(r.has("Error: at the end")) << r.output;
}

// One callback drains 100000 jobs, so the runner has to run the rest.
TEST_F(JsRunnerTest, OnStartEndsBeforeOnStopBegins)
{
  const auto r = runStrategy("", R"(
    async wait() { for (let i = 0; i < 100100; ++i) { await null; } }
    async onStart() { await this.wait(); console.error('start ended'); }
    async onStop() {
      console.error('stop began');
      await this.wait();
      console.error('stop ended');
    }
  )");
  EXPECT_EQ(r.exitCode, 0) << r.output;
  const auto started = r.output.find("start ended");
  const auto stopping = r.output.find("stop began");
  EXPECT_NE(started, std::string::npos) << r.output;
  EXPECT_LT(started, stopping) << r.output;
  EXPECT_TRUE(r.has("stop ended")) << r.output;
}

TEST_F(JsRunnerTest, AStrategyRegisteredAfterAnAwaitStarts)
{
  const auto r = run(R"(
    class S extends Strategy {
      constructor() { super({ exchange: 'T', symbols: ['A'] }); }
      onStart() { console.error('started'); }
    }
    (async () => { await null; lrvx.register(new S()); })();
  )");
  EXPECT_EQ(r.exitCode, 0) << r.output;
  EXPECT_TRUE(r.has("started")) << r.output;
}
