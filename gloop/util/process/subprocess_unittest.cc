// Copyright 2026 Google LLC.
//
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

// Removing the following header is prohibited as it can introduce undefined
// behavior.
// clang-format off
#include "gloop/enforce_gloop_support.h"
// clang-format on

#include "gloop/util/process/subprocess.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__linux__) && !defined(__ANDROID__)
#include <dirent.h>
#include <sys/prctl.h>
#ifndef PR_SCHED_CORE
#define PR_SCHED_CORE 62
#endif
#ifndef PR_SCHED_CORE_GET
#define PR_SCHED_CORE_GET 0
#endif
#ifndef PR_SCHED_CORE_CREATE
#define PR_SCHED_CORE_CREATE 1
#endif
#ifndef PR_SCHED_CORE_SHARE_FROM
#define PR_SCHED_CORE_SHARE_FROM 3
#endif
#ifndef PR_SCHED_CORE_SCOPE_THREAD
#define PR_SCHED_CORE_SCOPE_THREAD 0
#endif
#endif

#include <algorithm>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/base/const_init.h"
#include "absl/cleanup/cleanup.h"
#include "absl/flags/flag.h"
#include "absl/functional/bind_front.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "gloop/base/file_toc.h"
#include "gloop/base/linux_syscall_support.h"
#include "gloop/base/logging_extensions.h"
#include "gloop/base/strerror.h"
#include "gloop/base/sysinfo.h"
#include "gloop/thread/executor.h"
#include "gloop/thread/fiber/bundle.h"
#include "gloop/thread/fiber/fiber-options.h"
#include "gloop/thread/fiber/fiber.h"
#include "gloop/thread/fiber/fifolifo-schedulers.h"
#include "gloop/thread/fiber/init-domain.h"
#include "gloop/thread/fiber/select.h"
#include "gloop/thread/thread.h"
#include "gloop/thread/thread_options.h"
#include "gloop/util/functional/from_callback.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

ABSL_FLAG(bool, test_overcommit_avoidance, false,
          "Attempt to check whether "
          "SubProcess can successfully avoid overcomitting memory when "
          "starting a new process. This is dangerous and could make your "
          "machine unusable. Do not run on the automated test cluster.");

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::AnyOf;
using ::testing::HasSubstr;
using ::testing::IsEmpty;

// Linux write, with retry on EINTR.
inline ssize_t Write(int fd, const void* buffer, size_t count) {
  return TEMP_FAILURE_RETRY(write(fd, buffer, count));
}

// Helper method to generate command lines for ParentDeathSignal tests.
static std::string GetParentDeathSignalHelperCommand(
    int signum, absl::string_view pid_file, bool trigger_race_condition) {
  return absl::StrFormat(
      "%s/_main/gloop/util/process/"
      "subprocess_unittest_helper "
      "--parent_death_signal=%d --pid_file=%s --trigger_race_condition=%d",
      ::testing::SrcDir(), signum, pid_file, trigger_race_condition);
}

class SubProcessTest : public ::testing::Test {
 protected:
  void SetUp() override {
    start_time_ = absl::Now();
    finish_time_ = absl::UnixEpoch();
    outcount_ = -1;
    *outdata_ = '\0';
    last_status_ = 0;
  }

  // This is just reads whatever data is available on stdout and stores
  // it in "outdata_".
  void ExitHandler(SubProcess* sp) {
    LOG(INFO) << "Exit Handler!";
    int outfd = sp->GetFD(CHAN_STDOUT);
    if (outfd >= 0) {
      outcount_ = read(outfd, outdata_, sizeof(outdata_) - 1);
      CHECK_GE(outcount_, 0);
      outdata_[outcount_] = '\0';
    } else {
      outcount_ = 0;
      *outdata_ = '\0';
    }
  }

  std::function<void(SubProcess*)> ExitHandlerCallback() {
    return absl::bind_front(&SubProcessTest::ExitHandler, this);
  }

  void ChangeHandler(SubProcess* sp, int status) {
    LOG(INFO) << "Change Handler, status = " << status;
    last_status_ = status;
  }

  ::util::functional::CallbackFunctor<SubProcess*, int>
  ChangeHandlerCallback() {
    return absl::bind_front(&SubProcessTest::ChangeHandler, this);
  }

  void CheckRusage(const char* tag, SubProcess* sp) {
    struct rusage usage;
    sp->GetResourceUsage(&usage);
    double utime = usage.ru_utime.tv_sec + usage.ru_utime.tv_usec / 1000000.0;
    double stime = usage.ru_stime.tv_sec + usage.ru_stime.tv_usec / 1000000.0;
    char buf[150];
    snprintf(buf, sizeof(buf),
             "%s: maxrss=%ld utime=%f stime=%f minflt=%lu majflt=%lu", tag,
             usage.ru_maxrss, utime, stime, usage.ru_minflt, usage.ru_majflt);
    LOG(INFO) << buf;

    CHECK_LE(start_time_, sp->start_time());
    CHECK_LE(sp->start_time(), sp->finish_time());
    CHECK_LE(sp->finish_time(), finish_time_);
    CHECK_GT(usage.ru_maxrss, 0);
    CHECK_GE(utime, 0.0);
    CHECK_GE(stime, 0.0);
    CHECK_GE(usage.ru_minflt, 0);
    CHECK_GE(usage.ru_majflt, 0);
  }

  char outdata_[5000];
  int outcount_ = -1;
  int last_status_ = 0;
  absl::Time start_time_;
  absl::Time finish_time_;
};

TEST_F(SubProcessTest, OverCommit) {
  if (!absl::GetFlag(FLAGS_test_overcommit_avoidance)) {
    return;
  }

  LOG(INFO) << "Trying to hog all available memory";
  std::vector<void*> mappings;
  size_t chunk_size = 100 << 20;
  for (;;) {
    void* addr = malloc(chunk_size);
    if (addr == nullptr) {
      break;
    }
    mappings.push_back(addr);
  }
  if (!mappings.empty()) {
    free(mappings.back());
    mappings.pop_back();
  }
  LOG(INFO) << "Allocated " << (mappings.size() * (chunk_size >> 20)) << "MB";

  pid_t pids[100];
  int nproc = 0;
  for (nproc = 0; nproc < sizeof(pids) / sizeof(pid_t);) {
    pids[nproc] = sys_fork();
    if (pids[nproc] < 0) {
      if (errno == ENOMEM) {
        LOG(INFO) << "Managed to exhaust all memory available to fork()";
      } else {
        PLOG(INFO) << "fork() failed with an unexpected error: ";
      }
      break;
    } else if (pids[nproc] > 0) {
      VLOG(2) << "Created dummy process pid=" << pids[nproc];
      nproc++;
    } else {
      poll(nullptr, 0, 30 * 1000);
    }
  }
  LOG(INFO) << "Forked " << nproc << " dummy child processes";

  ASSERT_NE(nproc, sizeof(pids) / sizeof(pid_t))
      << "Cannot test overcomitting; fork() still works"
      << "Try setting /proc/sys/vm/overcommit_memory to 2"
      << "and rerun this test";
  SubProcess sp;
  sp.SetChannelAction(CHAN_STDIN, ACTION_CLOSE);
  sp.SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
  sp.SetChannelAction(CHAN_STDERR, ACTION_CLOSE);
  sp.SetCommand({"echo", "-n", "Google"});
  sp.SetExitCallback(ExitHandlerCallback());
  sp.Start();
  CHECK(sp.Wait());

  LOG(INFO) << "Calling DoWait to get count";
  int count = SubProcess::DoWait();

  EXPECT_EQ(count, 0) << "Not all processes died - " << count
                      << " still running";
  ASSERT_GE(outcount_, 0) << "Exit callback didn't happen.";
  EXPECT_EQ(std::string(outdata_), "Google")
      << "Process did not write expected output: '" << outdata_ << "'";

  while (nproc > 0) {
    int status;
    VLOG(2) << "Killing pid=" << pids[nproc - 1];
    CHECK(!kill(pids[--nproc], SIGKILL));
    CHECK_EQ(waitpid(pids[nproc], &status, 0), pids[nproc]);
    CHECK(WIFSIGNALED(status));
    CHECK_EQ(WTERMSIG(status), SIGKILL);
  }
  LOG(INFO) << "Killed all dummy child processes";

  while (!mappings.empty()) {
    free(mappings.back());
    mappings.pop_back();
  }
  LOG(INFO) << "Released all memory";
}

TEST_F(SubProcessTest, MissingDir) {
  SubProcess sp;
  sp.SetChannelAction(CHAN_STDIN, ACTION_DUPPARENT);
  sp.SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
  sp.SetChannelAction(CHAN_STDERR, ACTION_CLOSE);
  sp.SetShellCommand(":");
  sp.SetDirectory("/No Such Directory!");
  sp.Start();
  CHECK(sp.Wait());
  CHECK(sp.exit_status());
}

TEST_F(SubProcessTest, NoFileHandles) {
  SubProcess sp;
  sp.SetChannelAction(CHAN_STDIN, ACTION_CLOSE);
  sp.SetChannelAction(CHAN_STDOUT, ACTION_CLOSE);
  sp.SetChannelAction(CHAN_STDERR, ACTION_CLOSE);
  sp.SetCommand({"cat"});
  sp.SetExitCallback(ExitHandlerCallback());
  sp.Start();
  CHECK(sp.Wait());
  finish_time_ = absl::Now();

  LOG(INFO) << "Calling DoWait to get count";
  int count = SubProcess::DoWait();

  EXPECT_EQ(count, 0) << "Not all processes died - " << count
                      << " still running";
  EXPECT_GE(outcount_, 0) << "Exit callback didn't happen.";
}

// Verify that SetInheritHigherFDs() works, but doesn't leak fds
// which SubProcess itself creates into the child.
TEST_F(SubProcessTest, InheritOnlyExpectedFDs) {
  int high_fd;
  PCHECK((high_fd = fcntl(0, F_DUPFD, 999)) >= 999);
  SubProcess sp;
  sp.SetInheritHigherFDs(true);
  sp.SetCommand({"ls", "-U", "/proc/self/fd"});
  sp.SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
  sp.Start();
  std::string stdout;
  int status = sp.Communicate(&stdout);
  EXPECT_EQ(status, 0);
  EXPECT_EQ(stdout, absl::StrCat("0\n1\n2\n3\n", high_fd, "\n"));
  PCHECK(close(high_fd) != -1);
}

TEST_F(SubProcessTest, InheritStandardStreamsAndNothingElse) {
  // This covers an edge case in CloseNonchannelFileDescriptors() where there is
  // a higher FD than the parent-to-child communication FD that must be closed.
  int high_fd;
  PCHECK((high_fd = fcntl(0, F_DUPFD, 999)) >= 999);
  SubProcess sp;
  sp.SetCommand({"ls", "-U", "/proc/self/fd"});
  sp.SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
  sp.Start();
  std::string stdout;
  int status = sp.Communicate(&stdout);
  EXPECT_EQ(status, 0);
  EXPECT_EQ(stdout, "0\n1\n2\n3\n");
  PCHECK(close(high_fd) != -1);
}

TEST_F(SubProcessTest, Pipe) {
  SubProcess sp1, sp2;
  sp1.SetChannelAction(CHAN_STDIN, ACTION_PIPE);
  sp1.SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
  sp1.SetChannelFD(CHAN_STDERR, dup(2));  //  View stderr.
  sp1.SetCommand({"cat"});
  sp1.Start();
  int infd = sp1.GetFD(CHAN_STDIN);
  const char* indata = "two words\n";
  PCHECK(Write(infd, indata, strlen(indata)) != -1);

  //  Connect the output of the first to the input of the second.
  sp2.SetChannelFD(CHAN_STDIN, &sp1, CHAN_STDOUT);
  sp2.SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
  sp2.SetChannelFD(CHAN_STDERR, dup(2));  //  View stderr.
  sp2.SetExitCallback(ExitHandlerCallback());
  const char* args[] = {"wc", nullptr};
  sp2.SetProgram("/usr/bin/wc", args);
  sp2.Start();

  //  Closing this will make both processes exit.
  sp1.Close(CHAN_STDIN);
  for (int i = 0; i < 5; i++) {
    if (SubProcess::DoWait() <= 0) break;
    absl::SleepFor(absl::Seconds(1));
  }

  LOG(INFO) << "Calling DoWait to get count";
  int count = SubProcess::DoWait();

  finish_time_ = absl::Now();

  EXPECT_EQ(count, 0) << "Not all processes died - " << count
                      << " still running";
  EXPECT_GE(outcount_, 0) << "Exit callback didn't happen.";
  EXPECT_EQ(std::string(outdata_), "      1       2      10\n")
      << "Process output doesn't match.";

  CheckRusage("cat", &sp1);
  CheckRusage("wc", &sp2);

  CHECK_LE(sp1.start_time(), sp2.start_time());
  //  This check isn't reliable, because it depends on the order in which
  //  they are reaped by DoWait(), which is non-deterministic.
  //  CHECK_LE(sp1.finish_time(), sp2.finish_time());
}

TEST_F(SubProcessTest, DupParent) {
  // Testing that ACTION_DUPPARENT works for file descriptors > 2.
  // The setup itself is silly and not how you should do it with
  // SubProcess.

  int pipefd[2];
  PCHECK(pipe(pipefd) != -1);
  PCHECK(fcntl(pipefd[1], F_SETFD, FD_CLOEXEC) != -1);

  SubProcess sp(pipefd[0] + 1);
  sp.SetChannelAction(CHAN_STDIN, ACTION_CLOSE);
  sp.SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
  sp.SetChannelAction(CHAN_STDERR, ACTION_DUPPARENT);  //  View stderr.
  sp.SetChannelAction(static_cast<Channel>(pipefd[0]), ACTION_DUPPARENT);

  sp.SetShellCommand(absl::StrFormat("cat <&%d", pipefd[0]));
  sp.SetExitCallback(ExitHandlerCallback());
  sp.Start();

  int infd = pipefd[1];
  const char* indata = "two words\n";
  PCHECK(Write(infd, indata, strlen(indata)) != -1);
  PCHECK(close(infd) != -1);
  PCHECK(close(pipefd[0]) != -1);

  for (int i = 0; i < 5; i++) {
    if (SubProcess::DoWait() <= 0) break;
    absl::SleepFor(absl::Seconds(1));
  }

  LOG(INFO) << "Calling DoWait to get count";
  int count = SubProcess::DoWait();

  EXPECT_EQ(0, count) << "Not all processes died - " << count
                      << " still running";
  EXPECT_GE(outcount_, 0) << "Exit callback didn't happen.";
  EXPECT_STREQ(indata, outdata_) << "Process output doesn't match.";
}

TEST_F(SubProcessTest, DupParentManyTimes) {
  // Testing that ACTION_DUPPARENT works for a lot of fds.
  const int kNumPipes = 100;
  int pipefd[kNumPipes][2];
  int max_pipe_fd = 0;
  for (int i = 0; i < kNumPipes; ++i) {
    PCHECK(pipe(pipefd[i]) != -1);
    PCHECK(fcntl(pipefd[i][1], F_SETFD, FD_CLOEXEC) != -1);
    if (pipefd[i][0] > max_pipe_fd) {
      max_pipe_fd = pipefd[i][0];
    }
  }

  SubProcess sp(max_pipe_fd + 1);

  sp.SetChannelAction(CHAN_STDIN, ACTION_CLOSE);
  sp.SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
  sp.SetChannelAction(CHAN_STDERR, ACTION_DUPPARENT);  //  View stderr.
  for (int i = 0; i < kNumPipes; ++i) {
    sp.SetChannelAction(static_cast<Channel>(pipefd[i][0]), ACTION_DUPPARENT);
  }

  for (int i = 0; i < kNumPipes; ++i) {
    const std::string shell_command = absl::StrCat("cat <&", pipefd[i][0]);
    sp.SetShellCommand(shell_command);
    sp.SetExitCallback(ExitHandlerCallback());
    sp.Start();

    const int infd = pipefd[i][1];
    const std::string indata = absl::StrCat(i);
    PCHECK(Write(infd, indata.c_str(), indata.size()) != -1);
    PCHECK(close(infd) != -1);
    for (int j = 0; j < 5; ++j) {
      if (SubProcess::DoWait() <= 0) break;
      absl::SleepFor(absl::Seconds(1));
    }

    LOG(INFO) << "Iteration " << i << ": Calling DoWait to get count";
    int count = SubProcess::DoWait();

    EXPECT_EQ(0, count) << "Not all processes died - " << count
                        << " still running";
    EXPECT_GE(outcount_, 0) << "Exit callback didn't happen.";

    EXPECT_EQ(indata, outdata_) << "Process output doesn't match.";
  }

  for (int i = 0; i < kNumPipes; ++i) {
    PCHECK(close(pipefd[i][0]) != -1);
  }
}

//  This is the same test as for TestPipe, except that we call
//  ::Wait() to wait for the processes to finish.
//  Sorry for the repetition.
TEST_F(SubProcessTest, Wait) {
  SubProcess sp1, sp2;
  sp1.SetChannelAction(CHAN_STDIN, ACTION_PIPE);
  sp1.SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
  sp1.SetChannelFD(CHAN_STDERR, dup(2));  //  View stderr.
  sp1.SetCommand({"cat"});
  sp1.Start();
  int infd = sp1.GetFD(CHAN_STDIN);
  const char* indata = "two words\n";
  PCHECK(Write(infd, indata, strlen(indata)) != -1);

  //  Connect the output of the first to the input of the second.
  sp2.SetChannelFD(CHAN_STDIN, &sp1, CHAN_STDOUT);
  sp2.SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
  sp2.SetChannelFD(CHAN_STDERR, dup(2));  //  View stderr.
  sp2.SetExitCallback(ExitHandlerCallback());
  const char* args[] = {"wc", nullptr};
  sp2.SetProgram("/usr/bin/wc", args);
  sp2.Start();

  //  Closing this will make both processes exit.
  sp1.Close(CHAN_STDIN);
  CHECK(sp1.Wait());
  CHECK(sp2.Wait());
  finish_time_ = absl::Now();

  LOG(INFO) << "Calling DoWait to get count";
  int count = SubProcess::DoWait();

  EXPECT_EQ(count, 0) << "Not all processes died - " << count
                      << " still running";
  EXPECT_GE(outcount_, 0) << "Exit callback didn't happen.";
  EXPECT_EQ(std::string(outdata_), "      1       2      10\n")
      << "Process output doesn't match.";

  CheckRusage("cat", &sp1);
  CheckRusage("wc", &sp2);

  CHECK_LE(sp1.start_time(), sp2.start_time());
  CHECK_LE(sp1.start_time(), sp1.finish_time());
  CHECK_LE(sp2.start_time(), sp2.finish_time());
  // We cannot make any assertion about the relative order of finish times.
  // The processes may end out of order, and we may notice out of order
  // because any thread may call DoWait() at any time.
}

TEST_F(SubProcessTest, WaitDoesntDeadlockFibers) {
  SubProcess sp;
  sp.SetChannelAction(CHAN_STDIN, ACTION_PIPE);
  sp.SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
  sp.SetChannelFD(CHAN_STDERR, dup(2));
  sp.SetCommand({"cat"});
  sp.Start();

  // Start two fibers. The first waits on sp and the second closes STDIN,
  // which causes sp to exit. The scheduler is FIFO to ensure the wait fiber
  // executes first, and has one slot to ensure the fibers execute serially.
  // If wait is not properly annotated as a blocking operation (with SPBR/FPBR),
  // the first fiber will block the second fiber from making progress and the
  // test will deadlock.
  auto sched = thread::NewChildFIFOScheduler(
      thread::DefaultDomain()->root_scheduler(), 1);
  thread::TreeOptions opt;
  opt.set_scheduler(sched);
  auto root = thread::NewTree(opt, [&sp] {
    thread::Bundle b;
    b.Add([&sp] { sp.Wait(); });
    b.Add([&sp] { sp.Close(CHAN_STDIN); });
    b.JoinAll();
  });

  auto deadline = absl::Now() + absl::Seconds(5);
  CHECK_EQ(0, thread::SelectUntil(deadline, {root->OnJoinable()}));
  root->Join();
  sched->Orphan();
}

// -----------------------------------------------------------
// Regression test: the SubProcess destructor must wait for
// pending callbacks, rather than crashing if there is one.

// SubProcess allows any thread to call DoWait() at any time.
// It also allows the destructor to the called without Wait()
// having been called.   Therefore, SubProcess must tolerate
// the destructor being called while DoWait() is running an
// exit callback.

// This test uses synchronization and sleeps in the exit handler to adjust the
// timing of process cleanup, and another thread (the default Executor, in
// fact), to call DoWait() asynchronously so that it is extremely likely that
// the thread that created the process is destroying the SubProcess while the
// exit handler runs.  This sequence used to reliably cause a crash until the
// Await() was added to the destructor.

ABSL_CONST_INIT static absl::Mutex delay_mu(absl::kConstInit);
static bool delay_exit_start = false;
static bool delay_delete_done = false;

static void DelayExitHandler(SubProcess* sp) {
  delay_mu.lock();
  delay_exit_start = true;  // tell Start()ing thread of exit
  delay_mu.unlock();

  absl::SleepFor(absl::Seconds(1));  // give a chance for delete to occur

  delay_mu.lock();
  CHECK(!delay_delete_done);  // delete should not have happened yet
  delay_mu.unlock();
}

static void VoidDoWait() { SubProcess::DoWait(); }

static absl::StatusOr<char> ReadProcState(const char* spec, pid_t pid) {
  absl::StatusOr<base::ParsedProcessStat> parsed = ParseProcessStat(spec, pid);
  if (!parsed.ok()) {
    return parsed.status();
  }

  return parsed->GetState();
}

TEST_F(SubProcessTest, WaitDelayed) {
  delay_exit_start = false;
  delay_delete_done = false;
  SubProcess* sp = new SubProcess;
  sp->SetCommand({"true"});
  sp->SetExitCallback(&DelayExitHandler);
  sp->Start();

  while (sp->running()) {
    thread::Executor::DefaultExecutor()->Schedule(&VoidDoWait);
    absl::SleepFor(absl::Milliseconds(100));
  }

  // wait for exit handler to start
  delay_mu.LockWhen(absl::Condition(&delay_exit_start));
  delay_mu.unlock();

  // It is legal to delete the SubProcess without calling Wait().
  delete sp;  // deletion; should be delayed until exit handler finishes

  delay_mu.lock();
  delay_delete_done = true;  // mark the delete as done
  delay_mu.unlock();
}

// -----------------------------------------------------------

//  Some kernels have problems with wait, if the child process is being
//  traced at the same time. Verify that SubProcess::Wait() can work around
//  this problem.

#if 0
//  Unfortunately, it appears that when trying hard enough, it is still
//  possible to trigger the kernel bug. This causes flaky test behavior.
//  As there is really not much we can do, this test is not actually
//  providing any more data. We might as well remove it.
//  See http://b/issue?id=2749071 for a more detailed discussion

TEST_F(SubProcessTest, BuggyWait) {
  SubProcess sp;
  sp.SetChannelAction(CHAN_STDIN, ACTION_CLOSE);
  sp.SetChannelAction(CHAN_STDOUT, ACTION_CLOSE);
  sp.SetChannelAction(CHAN_STDERR, ACTION_CLOSE);
  sp.SetExitCallback(ExitHandlerCallback());
  const char * args[] = { "sleep", "3", nullptr };
  sp.SetProgram("/bin/sleep", args);
  sp.Start();

  int fd[2];
  CHECK(!pipe(fd));
  int data = sp.pid();

  pid_t pid = sys_fork();
  CHECK_GE(pid, 0) << "fork() failed";

  if (pid == 0) {
    if (sys_ptrace(PTRACE_ATTACH, data, 0, 0) < 0 ||
        sys_waitpid(pid, nullptr, __WALL) < 0) {
      data = -1;
      while (sys_write(fd[1], &data, sizeof(data)) < 0 && errno == EINTR) {}
      sys__exit(1);
    }
    while (sys_write(fd[1], &data, sizeof(data)) < 0 && errno == EINTR) {}
    sys_poll(0, 0, 3000);
    sys_ptrace_detach(data);
    sys__exit(0);
  } else {
    while (read(fd[0], &data, sizeof(data)) < 0 && errno == EINTR) {}
    CHECK(sp.CheckRunning());
    CHECK(sp.Wait());
    CHECK(!sp.CheckRunning());
    CHECK(sp.exit_normal());
    waitpid(pid, nullptr, 0);
  }
}
#endif

TEST_F(SubProcessTest, BadFile) {
  SubProcess sp1;
  sp1.SetChannelAction(CHAN_STDIN, ACTION_PIPE);
  sp1.SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
  sp1.SetChannelAction(CHAN_STDERR, ACTION_MAPTOSTDOUT);
  sp1.SetExitCallback(ExitHandlerCallback());
  const char* argv[] = {"/bin/atbatcat", nullptr};
  sp1.SetProgram(argv[0], argv);
  CHECK(!sp1.Start());
  CHECK_EQ(errno, ENOENT);
  CHECK_EQ(sp1.exit_status(), SubProcess::kExecFailed);
  CHECK_EQ(sp1.exit_code(), SubProcess::kExecFailed);
  const std::string err = sp1.error_text();
  EXPECT_THAT(err, HasSubstr(argv[0]));
  EXPECT_THAT(
      err, HasSubstr("exec() failed (errno = 2): No such file or directory"));

  sp1.Close(CHAN_STDIN);

  // Technically, we should not be checking exit_signum, if Start() failed,
  // but the old API always set the exit status to SIGABRT when exec()
  // fails. SubProcess maintains these semantics for backwards
  // compatibility, and we should be checking them here.
  EXPECT_EQ(sp1.exit_signum(), SIGABRT)
      << "Process didn't exit on signal SIGABRT.  status=" << sp1.exit_status();

  CHECK_EQ(sp1.running(), false);
}

// The boolean parameter determines whether SubProcess::System() is used (true)
// or system() (false)
class SubProcessSystemTest : public SubProcessTest,
                             public ::testing::WithParamInterface<bool> {
 protected:
  // dup() the fd passed in and restore the original value to that fd when the
  // class goes out of scope.  CHECKs that this has worked since failure will
  // break unrelated tests.
  class AutoRestoringDupdFd {
   public:
    explicit AutoRestoringDupdFd(int fd) : fd_(fd) {
      PCHECK((saved_fd_ = dup(fd_)) != -1);
    }

    ~AutoRestoringDupdFd() {
      CHECK_EQ(dup2(saved_fd_, fd_), fd_);
      PCHECK(close(saved_fd_) != -1);
    }

   private:
    int fd_;  // What fd we saved from and will restore to (usually 0, 1, or 2)
    int saved_fd_;
  };

  // Save the current fd, create a pipe(2) pair, set the appropriate end (reader
  // for fd=0, writer for others) on the fd, and restore everything on
  // destruction.  CHECK fails that this has worked since failure will break
  // unrelated tests.
  class AutoRestoringPipeFd {
   public:
    explicit AutoRestoringPipeFd(int fd)
        : save_fd_(fd), is_stdin_(fd == STDIN_FILENO) {
      PCHECK(pipe(pipes_) != -1);
      // Put the reader end into fd0 or the writer end into others.
      CHECK_EQ(dup2(pipes_[is_stdin_ ? 0 : 1], fd), fd);
    }

    ~AutoRestoringPipeFd() {
      // Do not check for errors, in case the test has already closed one end of
      // the pipes.
      close(pipes_[0]);
      close(pipes_[1]);
    }

    int GetParentEnd() {
      // Get the writer end for fd0, or the reader end for others.
      return pipes_[is_stdin_ ? 1 : 0];
    }

   private:
    // This will make sure that we restore fd back to what it was before.
    AutoRestoringDupdFd save_fd_;
    int pipes_[2];
    bool is_stdin_;
  };

  int CallSystem(const std::string& command) {
    if (GetParam()) {
      return SubProcess::System(command);
    }
    return system(command.c_str());
  }
};

TEST_P(SubProcessSystemTest, FilesClosed) {
  int fd, fd99;
  PCHECK((fd = open("/dev/null", O_RDONLY)) != -1);
  ASSERT_NE(fd, 99);
  PCHECK((fd99 = dup2(fd, 99)) != -1);

  ASSERT_EQ(CallSystem("[ ! -e /proc/self/fd/99 ]"), 0);

  PCHECK(close(fd) != -1);
  PCHECK(close(fd99) != -1);
}

TEST_P(SubProcessSystemTest, SystemStdinIsHookedUp) {
  std::string actual_out;
  int system_ret = 0;
  absl::Notification system_done;

  {
    // Put these in the smallest scope possible to allow e.g. EXPECT to
    // write to stdout.
    AutoRestoringPipeFd stdin_pipe(STDIN_FILENO), stdout_pipe(STDOUT_FILENO);

    // Start the system call in another thread.
    thread::Executor::DefaultExecutor()->Schedule(
        [this, &system_done, &system_ret] {
          CHECK_EQ(system_ret = CallSystem("rev"), 0);
          system_done.Notify();
        });

    const std::string test_text = "no palindromes, please\n";
    int stdin_sink_fd = stdin_pipe.GetParentEnd();
    PCHECK(write(stdin_sink_fd, test_text.data(), test_text.size()) ==
           test_text.size());
    PCHECK(close(stdin_sink_fd) != -1);

    std::vector<char> buf(test_text.size());
    while (actual_out.size() < test_text.size()) {
      int read_size = read(stdout_pipe.GetParentEnd(), buf.data(),
                           test_text.size() - actual_out.size());
      if (read_size <= 0) break;  // EOF or error
      actual_out.append(buf.data(), read_size);
    }
  }
  system_done.WaitForNotification();

  const std::string expected_out = "esaelp ,semordnilap on\n";
  EXPECT_EQ(expected_out, actual_out);
}

TEST_P(SubProcessSystemTest, SystemStdinReopensToDevNull) {
  AutoRestoringDupdFd saved_stdin(STDIN_FILENO);

  // Note: When running this on forge, it looks like stdin is already reopened
  // /dev/null.
  PCHECK(close(0) != -1);

  // Check that stdin is open and is /dev/null, even though the parent's stdin
  // is closed.  This is the default behavior for SubProcess::POpen, and we need
  // to make sure it happens for SubProcess::System() as well.
  CHECK_EQ(CallSystem("[[ -e /proc/self/fd/0 && "
                      "$(readlink /proc/self/fd/0) == /dev/null ]]"),
           0);
}

INSTANTIATE_TEST_SUITE_P(UseSubProcessSystem, SubProcessSystemTest,
                         ::testing::Values(false, true));

TEST_F(SubProcessTest, MeasureMemoryUsage) {
  SubProcess sp1;
  sp1.SetChannelAction(CHAN_STDIN, ACTION_CLOSE);
  sp1.SetChannelAction(CHAN_STDOUT, ACTION_CLOSE);
  sp1.SetChannelAction(CHAN_STDERR, ACTION_CLOSE);
  sp1.SetShellCommand("while true; do ps -ejH; done");

  SubProcess sp2;
  sp2.SetChannelAction(CHAN_STDIN, ACTION_CLOSE);
  sp2.SetChannelAction(CHAN_STDOUT, ACTION_CLOSE);
  sp2.SetChannelAction(CHAN_STDERR, ACTION_CLOSE);
  sp2.SetShellCommand("while true; do ps -ejH; done");

  // Start the children.
  ASSERT_TRUE(sp1.Start());
  ASSERT_TRUE(sp2.Start());
  ASSERT_TRUE(sp1.CheckRunning());
  ASSERT_TRUE(sp2.CheckRunning());
  // give some time to accumulate resource usage
  absl::SleepFor(absl::Seconds(2));
  int64_t rss1;
  EXPECT_EQ(2, SubProcess::ProcessListMemoryUsage(&rss1));
  EXPECT_LT(0, rss1);

  // Kill one process.
  ASSERT_TRUE(sp1.Kill(SIGKILL));
  for (int i = 0; i < 5; i++) {
    if (SubProcess::DoWait() <= 1) break;
    absl::SleepFor(absl::Seconds(1));
  }

  ASSERT_TRUE(!sp1.CheckRunning());

  // Total usage should drop since only 1 process running.
  int64_t rss2;
  EXPECT_EQ(SubProcess::ProcessListMemoryUsage(&rss2), 1);
  EXPECT_GT(rss1, rss2);

  // Kill second process.
  ASSERT_TRUE(sp2.Kill(SIGKILL));
  for (int i = 0; i < 5; i++) {
    if (SubProcess::DoWait() <= 0) break;
    absl::SleepFor(absl::Seconds(1));
  }
  ASSERT_TRUE(!sp2.CheckRunning());

  int64_t rss3;
  EXPECT_EQ(SubProcess::ProcessListMemoryUsage(&rss3), 0);
  EXPECT_EQ(rss3, 0);
}

TEST_F(SubProcessTest, ProcessGroups) {
  SubProcess sp1;
  pid_t child_pid;

  sp1.SetCommand({"sleep", "90"});

  // Start the child.
  CHECK(sp1.Start());
  child_pid = sp1.pid();
  CHECK(sp1.CheckRunning());
  CHECK_EQ(ProcessGroup(0), ProcessGroup(child_pid));
  // Try to kill a process group (should not exist).
  CHECK_LT(killpg(child_pid, SIGKILL), 0);
  for (int i = 0; i < 5; i++) {
    if (SubProcess::DoWait() <= 0) break;
    absl::SleepFor(absl::Seconds(1));
  }
  CHECK(sp1.CheckRunning());

  // Kill the process.
  CHECK(sp1.Kill(SIGKILL));
  for (int i = 0; i < 5; i++) {
    if (SubProcess::DoWait() <= 0) break;
    absl::SleepFor(absl::Seconds(1));
  }
  CHECK(!sp1.CheckRunning());

  // Now first set subprocess to get a new process group before exec.
  sp1.SetUseProcessGroup();
  CHECK(sp1.Start());
  child_pid = sp1.pid();
  CHECK(sp1.CheckRunning());
  CHECK_EQ(ProcessGroup(child_pid), child_pid);

  // Now we can kill the child's process group.
  CHECK_EQ(killpg(child_pid, SIGKILL), 0);
  for (int i = 0; i < 5; i++) {
    if (SubProcess::DoWait() <= 0) break;
    absl::SleepFor(absl::Seconds(1));
  }

  CHECK(!sp1.CheckRunning());
}

TEST_F(SubProcessTest, Sessions) {
  SubProcess sp1;
  pid_t child_pid;

  sp1.SetCommand({"sleep", "90"});

  // Start the child.
  CHECK(sp1.Start());
  child_pid = sp1.pid();
  CHECK(sp1.CheckRunning());

  CHECK_EQ(getsid(0), getsid(child_pid));

  // Kill the process.
  CHECK(sp1.Kill(SIGKILL));
  for (int i = 0; i < 5; i++) {
    if (SubProcess::DoWait() <= 0) break;
    absl::SleepFor(absl::Seconds(1));
  }
  CHECK(!sp1.CheckRunning());

  // Now first set subprocess to get a new process group before exec.
  sp1.SetUseSession();
  CHECK(sp1.Start());
  child_pid = sp1.pid();
  CHECK(sp1.CheckRunning());
  CHECK_EQ(getsid(child_pid), child_pid);

  sp1.Kill(SIGKILL);
  sp1.Wait();

  CHECK(!sp1.CheckRunning());
}

TEST_F(SubProcessTest, Priority) {
  SubProcess sp1;
  for (int priority = 0; priority < 15; priority += 3) {
    sp1.SetPriority(SubProcess::RELATIVE, priority);
    sp1.SetShellCommand(absl::StrFormat("test $(nice) = %d", priority));
    // Start the child.
    CHECK(sp1.Start());
    CHECK(sp1.Wait());
    CHECK_EQ(sp1.exit_status(), 0);
  }
  for (int priority = 0; priority < 15; priority += 3) {
    sp1.SetPriority(SubProcess::ABSOLUTE, priority);
    sp1.SetShellCommand(absl::StrFormat("test $(nice) = %d", priority));
    // Start the child.
    CHECK(sp1.Start());
    CHECK(sp1.Wait());
    CHECK_EQ(sp1.exit_status(), 0);
  }

  sp1.SetPriority(SubProcess::OFF, 8);
  sp1.SetShellCommand("test $(nice) = 0");
  // Start the child.
  CHECK(sp1.Start());
  CHECK(sp1.Wait());
  CHECK_EQ(sp1.exit_status(), 0);
}

TEST_F(SubProcessTest, RLimit) {
  SubProcess sp1;

  const int limit = 30 << 20;
  sp1.SetRLimit(RLIMIT_AS, limit, limit);
  // ulimit -v prints out KB not Bytes:
  sp1.SetShellCommand(absl::StrFormat("test $(ulimit -v) = %d", limit >> 10));
  // Start the child.
  CHECK(sp1.Start());
  CHECK(sp1.Wait());
  CHECK_EQ(sp1.exit_status(), 0);

  // test multiple rlimits:
  sp1.ClearRLimits();
  sp1.SetRLimit(RLIMIT_AS, 29 << 20, 29 << 20);
  sp1.SetRLimit(RLIMIT_AS, 20 << 20, 20 << 20);
  sp1.SetShellCommand(absl::StrFormat("test $(ulimit -v) = %d", 20 << 10));
  CHECK(sp1.Start());
  CHECK(sp1.Wait());
  CHECK_EQ(sp1.exit_status(), 0);

  // test no rlimits
  sp1.ClearRLimits();
  sp1.SetShellCommand("test $(ulimit -v) = unlimited");
  CHECK(sp1.Start());
  CHECK(sp1.Wait());
  CHECK_EQ(sp1.exit_status(), 0);

  // test broken glibc.
  sp1.ClearRLimits();
  LOG(INFO) << "infinity is " << RLIM_INFINITY;
  sp1.SetRLimit(RLIMIT_AS, RLIM_INFINITY, RLIM_INFINITY);
  // this should succeed on 2.4 kernels if glibc is working correctly.
  // NB: This shouldn't ever fail on 2.2 kernels.
  sp1.SetShellCommand("test $(ulimit -v) = unlimited");
  CHECK(sp1.Start());
  CHECK(sp1.Wait());
  CHECK_EQ(sp1.exit_status(), 0);
}

TEST_F(SubProcessTest, Umask) {
  int saved_umask = umask(022);
  umask(saved_umask);

  // Check that we can pass all possible umask values to a child.
  SubProcess sp;
  for (int mask = 0; mask <= 0777; ++mask) {
    sp.SetShellCommand(absl::StrFormat("test $(umask) = %04o", mask));
    sp.SetUmask(mask);
    CHECK(sp.Start());
    CHECK(sp.Wait());
    CHECK_EQ(sp.exit_status(), 0) << ": failed to set umask: " << mask;
    // Check that umask is unchanged in the parent.
    CHECK_EQ(saved_umask, umask(saved_umask));
  }

  SubProcess sp2;
  for (int i = 0; i < 2; ++i) {
    // Check that a fresh SubProcess starts out inheriting our umask.
    sp2.SetShellCommand(absl::StrFormat("test $(umask) = %04o", saved_umask));
    CHECK(sp2.Start());
    CHECK(sp2.Wait());
    CHECK_EQ(sp2.exit_status(), 0);
    // Check that we can set the mask, then reset it to inherit.
    sp2.SetUmask(0333);
    sp2.SetUmask(SubProcess::kInheritUmask);
  }
}

TEST_F(SubProcessTest, Wrappers) {
  std::string output;
  std::string error;
  int status;

  // Success, no output
  CHECK_EQ(SubProcess::GetStatusOutput("true", &output), 0);
  CHECK_EQ(output, "");

  // Failure, no output
  CHECK_NE((status = SubProcess::GetStatusOutput("false", &output)), -1);
  CHECK(WIFEXITED(status));
  CHECK_EQ(WEXITSTATUS(status), 1);
  CHECK_EQ(output, "");

  // Success, immediate output
  CHECK_EQ(SubProcess::GetStatusOutput("echo Foo", &output), 0);
  CHECK_EQ(output, "Foo\n");
  output.clear();

  // Success, delayed output
  CHECK_EQ(SubProcess::GetStatusOutput("sleep 5s; echo Bar", &output), 0);
  CHECK_EQ(output, "Bar\n");
  output.clear();

  // Failure, output
  status = SubProcess::GetStatusOutput("echo Foo; exit 42", &output);
  CHECK_NE(status, -1);
  CHECK(WIFEXITED(status));
  CHECK_EQ(WEXITSTATUS(status), 42);
  CHECK_EQ(output, "Foo\n");
  output.clear();

  // Signalled
  status = SubProcess::GetStatusOutput("kill -15 $$", &output);
  CHECK_NE(status, -1);
  CHECK(WIFSIGNALED(status));
  CHECK_EQ(WTERMSIG(status), 15);
  CHECK_EQ(output, "");

  CHECK_EQ(SubProcess::System("true"), 0);

  status = SubProcess::System("false");
  CHECK_NE(status, -1);
  CHECK(WIFEXITED(status));
  CHECK_EQ(WEXITSTATUS(status), 1);

  status = SubProcess::System("exit 42");
  CHECK_NE(status, -1);
  CHECK(WIFEXITED(status));
  CHECK_EQ(WEXITSTATUS(status), 42);

  status = SubProcess::System("kill -9 $$");
  CHECK_NE(status, -1);
  CHECK(WIFSIGNALED(status));
  CHECK_EQ(WTERMSIG(status), 9);

  // Success, immediate std output
  CHECK_EQ(SubProcess::GetStatusOutput("echo Foo", &output, &error), 0);
  CHECK_EQ(output, "Foo\n");
  CHECK_EQ(error, "");
  output.clear();
  error.clear();

  // Error, immediate std error
  CHECK_NE(SubProcess::GetStatusOutput("cat unkownfilewithdoesnotexit", &output,
                                       &error),
           0);
  CHECK_EQ(output, "");
  CHECK_NE(error, "");
  output.clear();
  error.clear();

  // Error, immediate std output and error
  CHECK_NE(
      SubProcess::GetStatusOutput("echo Foo; cat unkownfile", &output, &error),
      0);
  CHECK_EQ(output, "Foo\n");
  CHECK_NE(error, "");
  output.clear();
  error.clear();

  // Stdout and stderr is separated into two strings.
  CHECK_EQ(
      SubProcess::GetStatusOutput("echo foo; echo bar >&2", &output, &error),
      0);
  CHECK_EQ(output, "foo\n");
  CHECK_EQ(error, "bar\n");
  output.clear();
  error.clear();

  // Stdout and stderr are mixed together.
  CHECK_EQ(SubProcess::GetStatusOutput("echo foo; echo bar >&2", &output), 0);
  CHECK_EQ(output, "foo\nbar\n");
  output.clear();
  error.clear();
}

TEST_F(SubProcessTest, GetArgv) {
  // Test SetProgram with GetArgv.
  SubProcess sp1;
  CHECK(sp1.GetArgv() == nullptr);
  std::vector<std::string> input_argv;
  input_argv.push_back("/bin/cat");
  input_argv.push_back("-");
  sp1.SetProgram(input_argv[0], input_argv);
  const char* const* result_argv = sp1.GetArgv();
  CHECK_NE(result_argv, static_cast<void*>(nullptr));
  for (int i = 0; i < input_argv.size(); i++) {
    CHECK_EQ(input_argv[i], result_argv[i]);
  }

  // result_argv ends with a nullptr
  CHECK(result_argv[input_argv.size()] == nullptr);

  // Test SetCommand and SetShellCommand with GetArgv.  We make no guarantees
  // about the form of the argv we generate, only that it exists.
  sp1.SetCommand({"/usr/bin/diff", "x", "y"});
  CHECK(sp1.GetArgv() != nullptr);
  sp1.SetShellCommand("/usr/bin/diff x y");
  CHECK(sp1.GetArgv() != nullptr);
}

TEST_F(SubProcessTest, Abandoned) {
  pid_t pid1, pid2;

  // Start two child processes; mark one abandoned, and destroy both
  // SubProcess objects.
  // This test assumes that no other thread is calling DoWait(),
  // which is normally a bogus assumption.     We try to make it true in
  // this context by zapping SIGCHLD, and delaying so previous calls
  // to DoWait() have finished.
  // Stop SIGCHLD to ensure the zombies don't get cleaned up.
  signal(SIGCHLD, SIG_DFL);
  absl::SleepFor(absl::Seconds(
      2));  // wait until any previous handler invocation has finished
  {
    SubProcess sp1, sp2;
    sp1.SetCommand({"/bin/true"});
    sp2.SetCommand({"/bin/true"});
    CHECK(sp1.Start());
    pid1 = sp1.pid();
    CHECK(sp2.Start());
    pid2 = sp2.pid();
    sp1.SetAbandoned();
  }

  absl::SleepFor(absl::Seconds(1));

  // Both should be zombies now since no-one has waited for them
  EXPECT_THAT(ReadProcState("/proc/%d/stat", pid1), IsOkAndHolds('Z'));
  EXPECT_THAT(ReadProcState("/proc/%d/stat", pid2), IsOkAndHolds('Z'));

  // SubProcess::DoWait() should reap the first but not the second
  SubProcess::DoWait();
  EXPECT_THAT(ReadProcState("/proc/%d/stat", pid1),
              StatusIs(absl::StatusCode::kInternal));
  EXPECT_THAT(ReadProcState("/proc/%d/stat", pid2), IsOkAndHolds('Z'));
}

// SubProcess::SetParentDeathSignal() is only defined for Linux.
#ifdef PR_SET_PDEATHSIG
namespace {

void RemovePidFile(absl::string_view pid_file) {
  int rm_res = unlink(pid_file.data());
  PCHECK(rm_res == 0 || errno == ENOENT) << "Can't remove pid file";
}

int32_t ReadChildPid(absl::string_view pid_file) {
  static constexpr absl::Duration kSleepIncrement = absl::Milliseconds(100);
  static constexpr absl::Duration kMaxSleep = absl::Seconds(10);

  // Read the child process's PID.
  FILE* fp;
  for (absl::Duration slept = absl::ZeroDuration(); slept < kMaxSleep;
       slept += kSleepIncrement) {
    fp = fopen(pid_file.data(), "r");
    if (fp != nullptr) {
      break;
    }
    absl::SleepFor(kSleepIncrement);
  }
  CHECK(fp != nullptr);
  int32_t child_pid;
  CHECK_EQ(1, fscanf(fp, "%d", &child_pid));
  PCHECK(0 == fclose(fp));
  return child_pid;
}

}  // namespace

TEST_F(SubProcessTest, NoParentDeathSignal) {
  static const absl::Duration kWaitForDeath = absl::Seconds(1);
  std::string pid_file = absl::StrFormat("%s/parent_death_signal_helper.pid",
                                         ::testing::TempDir());
  RemovePidFile(pid_file);

  // Start a helper subprocess that will start its own child subprocess.  Don't
  // set a signal to get passed to the child when the helper is killed.
  SubProcess sp;
  sp.SetShellCommand(GetParentDeathSignalHelperCommand(0, pid_file, false));
  CHECK(sp.Start());
  pid_t helper_pid = sp.pid();

  const auto child_pid = ReadChildPid(pid_file);

  // Now kill the helper process.  The child process should still be around.
  sp.Kill(SIGTERM);
  sp.Wait();
  absl::SleepFor(kWaitForDeath);
  EXPECT_THAT(ReadProcState("/proc/%d/stat", helper_pid),
              StatusIs(absl::StatusCode::kInternal));
  EXPECT_THAT(ReadProcState("/proc/%d/stat", child_pid),
              IsOkAndHolds(AnyOf('S', 'R')));

  // Clean up.
  kill(child_pid, SIGTERM);
}
#endif

// SubProcess::SetParentDeathSignal() is only defined for Linux.
#ifdef PR_SET_PDEATHSIG
TEST_F(SubProcessTest, ParentDeathSignal) {
  static const absl::Duration kWaitForDeath = absl::Seconds(1);
  std::string pid_file = absl::StrFormat("%s/parent_death_signal_helper.pid",
                                         ::testing::TempDir());
  RemovePidFile(pid_file);

  // Now run the helper and tell it to set up the child to receive SIGTERM when
  // the helper is killed.
  SubProcess sp;
  sp.SetShellCommand(
      GetParentDeathSignalHelperCommand(SIGKILL, pid_file, false));
  CHECK(sp.Start());
  pid_t helper_pid = sp.pid();

  const auto child_pid = ReadChildPid(pid_file);

  // Both processes should be running initially.
  EXPECT_THAT(ReadProcState("/proc/%d/stat", helper_pid),
              IsOkAndHolds(AnyOf('S', 'R')));
  EXPECT_THAT(ReadProcState("/proc/%d/stat", child_pid),
              IsOkAndHolds(AnyOf('S', 'R')));

  // After we kill the helper and wait a bit, the child should also be dead.
  sp.Kill(SIGTERM);
  sp.Wait();
  absl::SleepFor(kWaitForDeath);
  EXPECT_THAT(ReadProcState("/proc/%d/stat", helper_pid),
              StatusIs(absl::StatusCode::kInternal));
  EXPECT_THAT(ReadProcState("/proc/%d/stat", child_pid),
              StatusIs(absl::StatusCode::kInternal));
}
#endif

// SubProcess::SetParentDeathSignal() is only defined for Linux.
#ifdef PR_SET_PDEATHSIG
TEST_F(SubProcessTest, ParentDeathSignalRaceCondition) {
  static const absl::Duration kWaitForDeath = absl::Seconds(1);
  std::string pid_file = absl::StrFormat("%s/parent_death_signal_helper.pid",
                                         ::testing::TempDir());
  RemovePidFile(pid_file);

  // Run the helper, telling its child to wait for the helper to die before
  // installing the parent death signal.
  SubProcess sp;
  sp.SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
  sp.SetShellCommand(
      GetParentDeathSignalHelperCommand(SIGKILL, pid_file, true));
  CHECK(sp.Start());
  pid_t helper_pid = sp.pid();

  const auto child_pid = ReadChildPid(pid_file);

  // Both processes should be running initially.
  EXPECT_THAT(ReadProcState("/proc/%d/stat", helper_pid),
              IsOkAndHolds(AnyOf('S', 'R')));
  EXPECT_THAT(ReadProcState("/proc/%d/stat", child_pid),
              IsOkAndHolds(AnyOf('S', 'R')));

  // After we kill the helper and wait a bit, the child should also be dead.
  sp.Kill(SIGTERM);
  sp.Wait();
  absl::SleepFor(kWaitForDeath);
  EXPECT_THAT(ReadProcState("/proc/%d/stat", helper_pid),
              StatusIs(absl::StatusCode::kInternal));
  EXPECT_THAT(ReadProcState("/proc/%d/stat", child_pid),
              StatusIs(absl::StatusCode::kInternal));
}
#endif

#ifdef PR_SET_THP_DISABLE
// Naively tests SetDisableThp does the right thing and does
// not break.
TEST_F(SubProcessTest, DisableThp) {
  int status;
  if (!ReadProcKeyword("/proc/self/status", 0, "THP_enabled:", "%d", &status) ||
      prctl(PR_GET_THP_DISABLE, 0, 0, 0, 0)) {
    // If THP is not enabled in the kernel, or has been explicitly disabled
    // before test, skip it.
    GTEST_SKIP();
  }

  auto cmd = absl::StrCat(::testing::SrcDir(),
                          "/_main/gloop/util/process/"
                          "subprocess_unittest_helper "
                          "--test_thp_disabled");

  for (const bool thp : {true, false}) {
    SubProcess sp;
    sp.SetShellCommand(cmd);
    if (!thp) sp.SetDisableThp();
    CHECK(sp.Start());
    sp.Wait();
    EXPECT_EQ(sp.exit_code(), (int)thp);
    // Ensure we never disable thp for caller, e.g. in the case where
    // fork was not enforced, and clone has been used.
    EXPECT_EQ(0, prctl(PR_GET_THP_DISABLE, 0, 0, 0, 0));
  }
}
#endif

// ExecChild() uses execv{e,} to launch the child's binary.  We do not
// use execvp or any other function that searches the PATH for the
// reasons set out in the function header comment for ExecChild.  It's
// also possible that some user of this library depends on PATH not
// being searched for security reasons.  Anyway, this test case exists
// to make sure that the behaviour doesn't get _accidentally_ changed.
TEST_F(SubProcessTest, PathNotSearched) {
  const char* args[] = {"true", nullptr};
  SubProcess sp;
  sp.SetProgram("true", args);
  sp.Start();
  sp.Wait();
  CHECK_EQ(errno, ENOENT);
  CHECK_EQ(sp.exit_status(), SubProcess::kExecFailed);
  CHECK_EQ(sp.exit_code(), SubProcess::kExecFailed);
  EXPECT_THAT(
      sp.error_text(),
      HasSubstr("exec() failed (errno = 2): No such file or directory"));
  CHECK_EQ(sp.running(), false);

  sp.SetProgram("/bin/true", args);
  sp.Start();
  sp.Wait();
  CHECK_EQ(sp.exit_code(), 0);
  CHECK_EQ(sp.running(), false);
}

TEST_F(SubProcessTest, ExecveViaFd) {
  const char* args[] = {"true", nullptr};
  int fd = open("/bin/true", O_RDONLY);
  ASSERT_NE(fd, -1);

  SubProcess sp;
  sp.SetProgram(fd, args);
  sp.Start();
  sp.Wait();
  CHECK_EQ(sp.exit_code(), 0);
  CHECK_EQ(sp.running(), false);
  close(fd);

  // Find an un-opened file descriptor.
  fd = -1;
  for (int i = 42; fd == -1 && i < std::numeric_limits<int>::max(); ++i) {
    int rc = TEMP_FAILURE_RETRY(fcntl(i, F_GETFD));
    if (rc == -1 && errno == EBADF) fd = i;
  }
  ASSERT_GE(fd, 0);

  sp.SetProgram(fd, args);
  sp.Start();
  sp.Wait();
  CHECK_EQ(sp.exit_status(), SubProcess::kExecFailed);
  CHECK_EQ(sp.exit_code(), SubProcess::kExecFailed);
  EXPECT_THAT(sp.error_text(),
              HasSubstr("fcntl(execve_fd_, F_SETFD, FD_CLOEXEC) "
                        "failed (errno = 9): Bad file descriptor"));
  CHECK_EQ(sp.running(), false);

  ASSERT_DEATH(sp.SetProgram(-1, args), "is not a valid file descriptor");
}

TEST_F(SubProcessTest, POpen) {
  char buf[256];
  // Check the "r" version of POpen()
  FILE* fp = SubProcess::POpen("echo hi", "r");
  int line = 0;
  while (fgets(buf, sizeof(buf), fp) != nullptr) {
    CHECK_EQ(strcmp(buf, "hi\n"), 0);
    CHECK_EQ(line, 0);
    line++;
  }
  CHECK_EQ(SubProcess::PClose(fp), 0);
  CHECK_EQ(line, 1);

  // Check both the "w" version of POpen(), and the fact that
  // stdout will remain un-redirected. The latter is tested by us
  // temporarily redirecting it to a pipe, and checking that the
  // child can write to it.
  int fd[2];
  CHECK_EQ(pipe(fd), 0);
  int orig_stdout = dup(1);
  CHECK_EQ(dup2(fd[1], 1), 1);
  CHECK_EQ(close(fd[1]), 0);
  fp = SubProcess::POpen("read x; echo -n $x; exit $x", "w");
  CHECK_EQ(dup2(orig_stdout, 1), 1);
  CHECK_EQ(close(orig_stdout), 0);
  fputs("17\n", fp);
  int status = SubProcess::PClose(fp);
  CHECK_EQ(WEXITSTATUS(status), 17);
  CHECK_EQ(read(fd[0], buf, sizeof(buf)), 2);
  CHECK(!strncmp(buf, "17", 2));
  CHECK_EQ(close(fd[0]), 0);
}

TEST_F(SubProcessTest, ChangedCallback) {
  SubProcess sp;
  sp.SetShellCommand("sleep 1; true");
  sp.SetCallbackOnChange(WUNTRACED, ChangeHandlerCallback());
  sp.Start();
  CHECK_EQ(true, sp.CheckRunning());
  CHECK_EQ(0, last_status_);
  // Stop and check for status.
  kill(sp.pid(), SIGSTOP);
  // TODO: This test relies on timing so it may be flakey.
  // If you can think of a better way to test this functionality
  // please do.
  for (int i = 0; i < 10; i++) {
    CHECK_EQ(true, sp.CheckRunning());
    if (WIFSTOPPED(last_status_)) {
      break;
    }
    absl::SleepFor(absl::Milliseconds(100));
  }
  CHECK(WIFSTOPPED(last_status_));
  // Continue and wait for exit.
  kill(sp.pid(), SIGCONT);
  sp.Wait();
  CHECK_EQ(sp.exit_code(), 0);
  CHECK_EQ(sp.running(), false);
}

TEST_F(SubProcessTest, NoShellInjection) {
  SubProcess sp;
  sp.SetCommand({"echo", "; exit 10"});
  CHECK(sp.Start());
  CHECK(sp.Wait());
  CHECK_EQ(sp.exit_status(), 0);
}

TEST_F(SubProcessTest, Communicate) {
  SubProcess sp;
  std::string input;
  std::string output;
  std::string error;
  const size_t input_length = 1024 * 1024 * 16;
  int status;
  input.reserve(input_length);
  for (size_t i = 0; i < 1024 * 1024; i++) {
    input.append("rstlneasdfghjkl;");
  }
  CHECK_EQ(input_length, input.size());
  sp.SetCommand({"cat"});
  sp.SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
  sp.SetChannelAction(CHAN_STDERR, ACTION_PIPE);
  sp.SetChannelAction(CHAN_STDIN, ACTION_PIPE);
  sp.Start();
  status = sp.Communicate(input, &output, &error);
  CHECK_EQ(input_length, input.size());
  CHECK_EQ(status, 0);
  CHECK_EQ(input, output);
  CHECK_EQ(std::string(""), error);
}

class CommunicateTest : public testing::Test {
 protected:
  std::unique_ptr<SubProcess> sp;
  bool input_done;
  static const char input[];
  static constexpr int kInputReps = 1000;  // 16k total

  void SetUp() override {
    input_done = false;
    sp = std::make_unique<SubProcess>();
  }

 public:
  void WriteInput() {
    int fd = sp->GetFD(CHAN_STDIN);
    int len = strlen(input);
    for (int i = 0; i < kInputReps; ++i) {
      PCHECK(Write(fd, input, len) != -1);
    }
    input_done = true;
    CHECK(sp->running())
        << "the process should not terminate until stdin is closed";
    sp->Close(CHAN_STDIN);
  }
};

const char CommunicateTest::input[] = "this is a test.\n";  // 16 chars

TEST_F(CommunicateTest, OutOfBandStdin) {
  std::string output;
  std::string error;

  // Start the subprocess.
  sp->SetCommand({"cat"});
  sp->SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
  sp->SetChannelAction(CHAN_STDERR, ACTION_PIPE);
  sp->SetChannelAction(CHAN_STDIN, ACTION_PIPE);
  sp->Start();
  // Clear non-blocking to simplify the writer loop.
  fcntl(sp->GetFD(CHAN_STDIN), F_SETFL, 0);

  // Start writing in another thread.
  thread::Executor::DefaultExecutor()->Schedule([this] { WriteInput(); });

  // Block until the process completes.
  EXPECT_EQ(0, sp->Communicate(&output, &error));
  EXPECT_TRUE(input_done);
  EXPECT_EQ(kInputReps * strlen(input), output.length());
  EXPECT_EQ(0, error.length());
}

TEST_F(CommunicateTest, NoStartFails) {
  std::string output;
  std::string error;

  sp->SetCommand({"echo", "abc"});
  sp->SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
  sp->SetChannelAction(CHAN_STDERR, ACTION_PIPE);

  // We failed to call Start(). This should fail quickly.
  EXPECT_NE(sp->Communicate(&output, &error), 0);
  EXPECT_THAT(output, IsEmpty());
  EXPECT_THAT(error, IsEmpty());
}

// A shell one-liner to write a lot of data, with stdout and stderr print
// statements interleaved.
const char* kOutputScript =
    "text=\"this is a test of the emergency broadcast system.\"; "
    "i=0; while [ $i -lt 1000 ]; do echo \"$text\"; echo \"$text\" >&2; "
    "i=$(( i + 1 )); done";

// Length of data written to each of stdout and stderr in the above script.
const int kOutputLength = 50 * 1000;

TEST_F(SubProcessTest, LotsOfOutput) {
  // Stdout and stderr are separate pipes, stored in separate strings.
  std::string output;
  std::string error;
  CHECK_EQ(SubProcess::GetStatusOutput(kOutputScript, &output, &error), 0);
  CHECK_EQ(kOutputLength, output.length());
  CHECK_EQ(kOutputLength, error.length());
}

TEST_F(SubProcessTest, LotsOfOutput_CombinedStdoutStderr) {
  // Stdout and stderr share the same pipe, stored in the same string.
  std::string output;
  CHECK_EQ(SubProcess::GetStatusOutput(kOutputScript, &output), 0);
  CHECK_EQ(2 * kOutputLength, output.length());
}

TEST_F(SubProcessTest, LotsOfOutput_NullOutput) {
  // Stdout and stderr share the same pipe, and are not stored (but are read).
  CHECK_EQ(SubProcess::GetStatusOutput(kOutputScript, nullptr), 0);
}

TEST_F(SubProcessTest, GetEnvironInheritsInitially) {
  SubProcess::EnvMap actual;
  SubProcess p;
  p.GetEnviron(&actual);
  EXPECT_TRUE(actual.contains("TEST_TMPDIR"));
}

TEST_F(SubProcessTest, GetEnvironOne) {
  SubProcess::EnvMap actual, expected;
  expected["FOO"] = "BAR";
  SubProcess p;
  p.SetEnviron(expected);
  p.GetEnviron(&actual);
  EXPECT_TRUE(expected == actual);
}

TEST_F(SubProcessTest, GetEnvironSeveral) {
  SubProcess::EnvMap actual, expected;
  expected["FOO"] = "Bar";
  expected["CAT"] = "Dog";
  expected["BANANAS"] = "Canteloupes";
  SubProcess p;
  p.SetEnviron(expected);
  p.GetEnviron(&actual);
  EXPECT_TRUE(expected == actual);
}

TEST_F(SubProcessTest, GetEnvironSeveralWithExisting) {
  SubProcess::EnvMap actual, expected;
  actual["EXISTING"] = "Already here";
  expected["FOO"] = "Bar";
  expected["CAT"] = "Dog";
  expected["BANANAS"] = "Canteloupes";
  SubProcess p;
  p.SetEnviron(expected);
  p.GetEnviron(&actual);
  EXPECT_EQ("Already here", actual["EXISTING"]);
  EXPECT_EQ("Bar", actual["FOO"]);
  EXPECT_EQ("Dog", actual["CAT"]);
  EXPECT_EQ("Canteloupes", actual["BANANAS"]);
}

TEST_F(SubProcessTest, GetDefaultEnviron) {
  // Get the current environment directly
  extern char** environ;
  int i = 0;
  for (char** env = environ; *env; env++, i++) {
  }  // find nullptr
  std::set<std::string> orig(environ, environ + i);

  // Get the current environment from SubProcess.
  SubProcess::EnvMap default_env = SubProcess::GetThisProcessEnviron();
  EXPECT_EQ(default_env.size(), i);

  // Round-trip default_env though SubProcess
  SubProcess p;
  p.SetEnviron(default_env);
  const char* const* round_trip = p.GetEnviron();

  // Check the set of environment values match the origonal.
  i = 0;
  for (const char* const* env = round_trip; *env; env++, i++) {
  }  // find nullptr
  std::set<std::string> ret(round_trip, round_trip + i);
  EXPECT_EQ(orig, ret);
}

TEST_F(SubProcessTest, SetEnvironHugepageHint) {
  const char* const envp[] = {"FOO=BAR", "GOOGLE_MLOCK_HINT=BAZ", nullptr};
  SubProcess::EnvMap in;
  in["FOO"] = "BAR";
  in["GOOGLE_MLOCK_HINT"] = "BAZ";
  SubProcess::EnvMap out;

  // Confirm we pass GOOGLE_MLOCK_HINT.
  {
    SubProcess p;
    p.SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
    p.SetProgram("/usr/bin/env", {"/usr/bin/env"});

    p.SetEnviron(envp);
    p.GetEnviron(&out);
    EXPECT_EQ(2, out.size());
    EXPECT_EQ("BAR", out["FOO"]);
    EXPECT_EQ("BAZ", out["GOOGLE_MLOCK_HINT"]);

    p.SetEnviron(in);
    p.GetEnviron(&out);
    EXPECT_EQ(2, out.size());
    EXPECT_EQ("BAR", out["FOO"]);
    EXPECT_EQ("BAZ", out["GOOGLE_MLOCK_HINT"]);

    p.Start();
    std::string output;
    p.Communicate(&output);

    EXPECT_THAT(output, testing::ContainsRegex("FOO=BAR"));
    EXPECT_THAT(output, testing::ContainsRegex("GOOGLE_MLOCK_HINT=BAZ"));
  }
}

class InheritedSubProcess : public SubProcess {
 public:
  InheritedSubProcess() = default;
  // This type is neither copyable nor movable.
  InheritedSubProcess(const InheritedSubProcess&) = delete;
  InheritedSubProcess& operator=(const InheritedSubProcess&) = delete;

  ~InheritedSubProcess() override = default;

  int exit_status() const override { return exit_status_; }

  void set_exit_status(int status) { exit_status_ = status; }

 private:
  int exit_status_ = 0;
};

TEST_F(SubProcessTest, OverrideExitStatus) {
  InheritedSubProcess sp;
  sp.set_exit_status(SubProcess::kExecFailed);
  EXPECT_EQ(SubProcess::kExecFailed, sp.exit_status());
  EXPECT_FALSE(sp.exit_normal());
  EXPECT_EQ(SubProcess::kExecFailed, sp.exit_code());
  EXPECT_EQ(6, sp.exit_signum());

  // Simulate an exit code (88).
  sp.set_exit_status(55 << 8);
  EXPECT_FALSE(sp.exit_normal());
  EXPECT_EQ(55, sp.exit_code());
  EXPECT_EQ(0, sp.exit_signum());

  // Simulate a SIGKILL signal.
  sp.set_exit_status(SIGKILL);
  EXPECT_FALSE(sp.exit_normal());
  EXPECT_EQ(SubProcess::kWasKilled, sp.exit_code());
  EXPECT_EQ(SIGKILL, sp.exit_signum());

  // Simulate exit code 0 (normal and good).
  sp.set_exit_status(0);
  EXPECT_TRUE(sp.exit_normal());
  EXPECT_EQ(0, sp.exit_code());
  EXPECT_EQ(0, sp.exit_signum());
}

TEST_F(SubProcessTest, FdRace) {
  // This test tries to find bugs where the part of Subprocess that runs
  // before forking/cloning makes assumptions about which numbers will be
  // assigned to FDs it opens.
  const size_t kNumFds = 64;
  int fds[kNumFds];

  for (size_t i = 0; i < std::size(fds); ++i) {
    fds[i] = TEMP_FAILURE_RETRY(open("/dev/null", O_RDONLY));
  }

  absl::Notification done;
  std::vector<std::unique_ptr<ClosureThread>> cts;

  const size_t kNumThreads = 4;
  thread::Options thread_options;
  thread_options.set_joinable(true);
  for (size_t i = 0; i < kNumThreads; ++i) {
    auto* t =
        new ClosureThread(thread_options, "OpenCloser", [&done, &fds, i]() {
          while (!done.HasBeenNotified()) {
            close(fds[i]);
            fds[i] = open("/dev/null", O_RDONLY);
          }
        });
    t->Start();
    cts.emplace_back(t);
  }

  for (int j = 0; j < 1000; j++) {
    SubProcess proc(kNumFds + 1);
    proc.SetChannelAction(CHAN_STDIN, ACTION_PIPE);
    proc.SetProgram("/bin/true", {"true"});
    proc.EnableChildSetupLogs(true);
    ASSERT_TRUE(proc.Start());
    ASSERT_TRUE(proc.Wait());
  }

  done.Notify();

  for (const auto& t : cts) {
    t->Join();
  }

  for (size_t i = 0; i < std::size(fds); ++i) {
    close(fds[i]);
  }
}

// Closes the given descriptors in the child right after fork(). This gives the
// child the descriptor table it would inherit if another parent thread closed
// those descriptors between Start() opening its own fds and fork().
class HolePunchingSubProcess : public SubProcess {
 public:
  HolePunchingSubProcess(int nfds, std::vector<int> holes)
      : SubProcess(nfds), holes_(std::move(holes)) {}

 protected:
  void TEST_AfterForkBeforeExecEarly(int child_to_parent_fd) override {
    for (int fd : holes_) {
      lss_close(fd, &child_errno_);
    }
  }

 private:
  std::vector<int> holes_;
};

TEST_F(SubProcessTest, StartToleratesAlreadyClosedChildFd) {
  const int kNumFds = 8;
  // Occupy every descriptor below kNumFds, so none of the fds Start() opens
  // lands below kNumFds.
  std::vector<int> fillers;
  for (;;) {
    int fd = open("/dev/null", O_RDONLY);
    ASSERT_GE(fd, 0);
    if (fd >= kNumFds) {
      close(fd);
      break;
    }
    fillers.push_back(fd);
  }
  absl::Cleanup close_fillers = [&fillers] {
    for (int fd : fillers) close(fd);
  };

  // Close fds 4 and 6 in the child. The child's open("/dev/null") reuses fd 4.
  // Fd 6 stays closed, so when the child later closes every descriptor below
  // kNumFds it hasn't been told to keep, close(6) returns EBADF, and Start()
  // must still succeed.
  HolePunchingSubProcess proc(kNumFds, {4, 6});
  proc.SetProgram("/bin/true", {"true"});
  proc.EnableChildSetupLogs(true);
  ASSERT_TRUE(proc.Start()) << proc.error_text();
  ASSERT_TRUE(proc.Wait());
  EXPECT_EQ(0, proc.exit_status());
}

TEST_F(SubProcessTest, StartClosesSetChannelFdsOnSocketpairFailure) {
  int stdout_pipe[2];
  ASSERT_EQ(pipe(stdout_pipe), 0);
  absl::Cleanup close_stdout_read = [&stdout_pipe]() { close(stdout_pipe[0]); };
  absl::Cleanup close_stdout_write = [&stdout_pipe]() {
    close(stdout_pipe[1]);
  };

  int stdin_pipe[2];
  ASSERT_EQ(pipe(stdin_pipe), 0);
  absl::Cleanup close_stdin_read = [&stdin_pipe]() { close(stdin_pipe[0]); };
  absl::Cleanup close_stdin_write = [&stdin_pipe]() { close(stdin_pipe[1]); };

  // Leave channel 3 unset so both populated and unset `set_fd_` entries are
  // exercised alongside duplicate FDs across CHAN_STDOUT and CHAN_STDERR.
  SubProcess sp(/*nfds=*/4);
  sp.SetProgram("/bin/echo", {"echo", "reused"});
  sp.SetChannelFD(CHAN_STDIN, stdin_pipe[0]);
  sp.SetChannelFD(CHAN_STDOUT, stdout_pipe[1]);
  sp.SetChannelFD(CHAN_STDERR, stdout_pipe[1]);

  bool started = true;
  int start_errno = 0;
  int stdin_getfd_rc = 0;
  int stdin_getfd_errno = 0;
  int stdout_getfd_rc = 0;
  int stdout_getfd_errno = 0;
  {
    struct rlimit saved_rlim;
    ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &saved_rlim), 0);
    struct rlimit zero_rlim = saved_rlim;
    zero_rlim.rlim_cur = 0;
    ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &zero_rlim), 0);
    absl::Cleanup restore_rlim = [&saved_rlim]() {
      EXPECT_EQ(setrlimit(RLIMIT_NOFILE, &saved_rlim), 0);
    };

    std::move(close_stdin_read).Cancel();
    std::move(close_stdout_write).Cancel();
    started = sp.Start();
    start_errno = errno;

    // Probe while RLIMIT_NOFILE is still 0 so no other thread can open and
    // reuse these FD numbers before fcntl() runs.
    stdin_getfd_rc = fcntl(stdin_pipe[0], F_GETFD);
    stdin_getfd_errno = errno;
    stdout_getfd_rc = fcntl(stdout_pipe[1], F_GETFD);
    stdout_getfd_errno = errno;
  }

  EXPECT_FALSE(started);
  EXPECT_EQ(start_errno, EMFILE);
  EXPECT_FALSE(sp.running());
  EXPECT_EQ(sp.exit_status(), SubProcess::kExecFailed);
  EXPECT_THAT(sp.error_text(), HasSubstr(base::StrError(EMFILE)));
  EXPECT_EQ(stdin_getfd_rc, -1);
  EXPECT_EQ(stdin_getfd_errno, EBADF);
  EXPECT_EQ(stdout_getfd_rc, -1);
  EXPECT_EQ(stdout_getfd_errno, EBADF);

  // Verify `set_fd_` was reset on all channels so the SubProcess can be reused.
  int reuse_pipe[2];
  ASSERT_EQ(pipe(reuse_pipe), 0);
  absl::Cleanup close_reuse_read = [&reuse_pipe]() { close(reuse_pipe[0]); };
  sp.SetChannelAction(CHAN_STDIN, ACTION_CLOSE);
  sp.SetChannelFD(CHAN_STDOUT, reuse_pipe[1]);
  sp.SetChannelAction(CHAN_STDERR, ACTION_CLOSE);
  ASSERT_TRUE(sp.Start()) << sp.error_text();
  ASSERT_TRUE(sp.Wait());
  EXPECT_EQ(sp.exit_status(), 0);

  std::string output;
  char buf[64];
  ssize_t bytes_read = 0;
  while ((bytes_read =
              TEMP_FAILURE_RETRY(read(reuse_pipe[0], buf, sizeof(buf)))) > 0) {
    output.append(buf, bytes_read);
  }
  EXPECT_EQ(bytes_read, 0);
  EXPECT_EQ(output, "reused\n");
}

TEST_F(SubProcessTest, StartClosesSetChannelFdsWhenExecveFdInChannelRange) {
  class OverridableNumChanSubProcess : public SubProcess {
   public:
    explicit OverridableNumChanSubProcess(int nfds)
        : SubProcess(nfds), overridden_num_chan_(nfds) {}
    OverridableNumChanSubProcess(const OverridableNumChanSubProcess&) = delete;
    OverridableNumChanSubProcess& operator=(
        const OverridableNumChanSubProcess&) = delete;

    int num_chan() const override { return overridden_num_chan_; }
    void set_num_chan(int num_chan) { overridden_num_chan_ = num_chan; }

   private:
    int overridden_num_chan_;
  };

  constexpr int kNfds = 4;
  int exec_fd = open("/bin/true", O_RDONLY);
  ASSERT_GE(exec_fd, 0);
  absl::Cleanup close_exec_fd = [&exec_fd]() { close(exec_fd); };
  if (exec_fd < kNfds) {
    int moved_exec_fd = fcntl(exec_fd, F_DUPFD_CLOEXEC, kNfds);
    ASSERT_GE(moved_exec_fd, kNfds);
    close(exec_fd);
    exec_fd = moved_exec_fd;
  }

  int stdout_pipe[2];
  ASSERT_EQ(pipe(stdout_pipe), 0);
  absl::Cleanup close_stdout_read = [&stdout_pipe]() { close(stdout_pipe[0]); };
  absl::Cleanup close_stdout_write = [&stdout_pipe]() {
    close(stdout_pipe[1]);
  };
  ASSERT_EQ(fcntl(stdout_pipe[0], F_SETFL, O_NONBLOCK), 0);

  int stdin_pipe[2];
  ASSERT_EQ(pipe(stdin_pipe), 0);
  absl::Cleanup close_stdin_read = [&stdin_pipe]() { close(stdin_pipe[0]); };
  absl::Cleanup close_stdin_write = [&stdin_pipe]() { close(stdin_pipe[1]); };
  ASSERT_EQ(fcntl(stdin_pipe[1], F_SETFL, O_NONBLOCK), 0);

  OverridableNumChanSubProcess sp(kNfds);
  absl::Cleanup restore_num_chan = [&sp]() { sp.set_num_chan(kNfds); };
  sp.SetProgram(exec_fd, {"true"});
  sp.SetChannelFD(CHAN_STDIN, stdin_pipe[0]);
  sp.SetChannelFD(CHAN_STDOUT, stdout_pipe[1]);
  sp.SetChannelFD(CHAN_STDERR, stdout_pipe[1]);

  // Widen num_chan() after SetProgram() to reach Start()'s channel-range
  // early-return guard.
  sp.set_num_chan(exec_fd + 1);
  std::move(close_stdin_read).Cancel();
  std::move(close_stdout_write).Cancel();
  EXPECT_FALSE(sp.Start());
  EXPECT_FALSE(sp.running());

  // Non-blocking EOF / EPIPE confirms both channel FDs were closed without
  // racing on FD number reuse or blocking on regression.
  char byte = 0;
  EXPECT_EQ(TEMP_FAILURE_RETRY(read(stdout_pipe[0], &byte, 1)), 0);
  EXPECT_EQ(TEMP_FAILURE_RETRY(write(stdin_pipe[1], "x", 1)), -1);
  EXPECT_EQ(errno, EPIPE);

  // `exec_fd` is not owned by SubProcess and must remain open for reuse.
  EXPECT_NE(fcntl(exec_fd, F_GETFD), -1);

  // Restore num_chan() and verify all `set_fd_` slots were reset for reuse.
  sp.set_num_chan(kNfds);
  int reuse_pipe[2];
  ASSERT_EQ(pipe(reuse_pipe), 0);
  absl::Cleanup close_reuse_read = [&reuse_pipe]() { close(reuse_pipe[0]); };
  sp.SetChannelAction(CHAN_STDIN, ACTION_CLOSE);
  sp.SetChannelFD(CHAN_STDOUT, reuse_pipe[1]);
  sp.SetChannelAction(CHAN_STDERR, ACTION_CLOSE);
  ASSERT_TRUE(sp.Start()) << sp.error_text();
  ASSERT_TRUE(sp.Wait());
  EXPECT_EQ(sp.exit_status(), 0);
}

enum class FailWhen { NEVER, EARLY, LATE };

enum class FailHow {
  EXIT,
  KILL,
  TERM,
  CLOSE,
};

class DoomedSubProcess : public SubProcess {
 public:
  DoomedSubProcess() = default;
  // This type is neither copyable nor movable.
  DoomedSubProcess(const DoomedSubProcess&) = delete;
  DoomedSubProcess& operator=(const DoomedSubProcess&) = delete;

  FailWhen fail_when_ = FailWhen::NEVER;
  FailHow fail_how_ = FailHow::EXIT;

 protected:
  void TEST_AfterForkBeforeExecEarly(int child_to_parent_fd) override {
    if (fail_when_ == FailWhen::EARLY) {
      Fail(child_to_parent_fd);
    }
  }

  void TEST_AfterForkBeforeExecLate(int child_to_parent_fd) override {
    if (fail_when_ == FailWhen::LATE) {
      Fail(child_to_parent_fd);
    }
  }

 private:
  void Fail(int child_to_parent_fd) {
    if (fail_how_ == FailHow::EXIT) {
      lss_exit_group(2, &child_errno_);
    } else if (fail_how_ == FailHow::KILL) {
      lss_kill(lss_getpid(&child_errno_), SIGKILL, &child_errno_);
    } else if (fail_how_ == FailHow::TERM) {
      lss_kill(lss_getpid(&child_errno_), SIGTERM, &child_errno_);
    } else {
      CHECK(fail_how_ == FailHow::CLOSE);
      // Close child_to_parent_fd, so the parent gets EOF when reading from it.
      // This simulates a mythical kernel bug where the socket returns spurious
      // EOFs even though it is still open. We dup the fd to another socket so
      // that the remaining setup code in the child has a valid fd to write to,
      // even though it goes nowhere.
      int pair[2];
      lss_socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair,
                     &child_errno_);
      lss_dup3(pair[0], child_to_parent_fd, O_CLOEXEC, &child_errno_);
    }
  }
};

// Test what happens if the child process is signaled before it has a chance
// to send back any file descriptors for ACTION_PIPE channels. This simulates a
// situation where the child process is killed by a third party
// shortly after being spawned.
TEST_F(SubProcessTest, ImmediateFailureTest) {
  // Reduce the limit on the number of open fds to something fairly small, so
  // that later on we can confirm that we aren't leaking file descriptors.
  static const rlim_t kMaxFds = 100;
  struct rlimit rlim;
  PCHECK(getrlimit(RLIMIT_NOFILE, &rlim) != -1);
  // Save the current limits and restore them when the test ends.
  absl::Cleanup rlimt_restorer = [rlim] {
    LOG(INFO) << "Restoring RLIMIT_NOFILE to " << rlim.rlim_cur;
    PCHECK(setrlimit(RLIMIT_NOFILE, &rlim) != -1);
  };
  // Decrease the soft limit for the duration of this test.
  rlim.rlim_cur = std::min(rlim.rlim_cur, kMaxFds);
  LOG(INFO) << "Lowering RLIMIT_NOFILE to " << rlim.rlim_cur;
  PCHECK(setrlimit(RLIMIT_NOFILE, &rlim) != -1);

  DoomedSubProcess sp;
  sp.SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
  sp.SetChannelAction(CHAN_STDERR, ACTION_DUPPARENT);
  sp.EnableChildSetupLogs(true);
  sp.SetProgram("/bin/echo", {"echo", "Hello, World!"});

  for (FailHow how : {FailHow::KILL, FailHow::TERM}) {
    sp.fail_how_ = how;
    for (FailWhen when : {FailWhen::EARLY, FailWhen::LATE}) {
      LOG(INFO) << "Failing by " << static_cast<int>(how)
                << ((when == FailWhen::EARLY) ? " early" : " late");
      sp.fail_when_ = when;
      if (how == FailHow::KILL) {
        // When the child dies due to SIGKILL, Start() should fail with an
        // appropriate error message. We do this many times to make sure it
        // doesn't leak file descriptors.
        for (int i = 0; i < kMaxFds * 2; ++i) {
          ASSERT_FALSE(sp.Start());
          EXPECT_EQ(SubProcess::kExecFailed, sp.exit_status());
          EXPECT_THAT(
              sp.error_text(),
              HasSubstr(
                  "Child process failed unexpectedly, and before it called "
                  "exec(): Success"));
          LOG(INFO) << "Start() returned false, as expected, "
                       "because the child was killed.";
        }
        // Disable the early dying hack, and re-use the SubProcess object again
        // to make sure it wasn't left in a bad state.
        LOG(INFO) << "Trying normal case...";
        sp.fail_when_ = FailWhen::NEVER;
        ASSERT_TRUE(sp.Start());
        {
          std::string output;
          ASSERT_EQ(0, sp.Communicate(&output));
          EXPECT_EQ("Hello, World!\n", output);
        }
        EXPECT_EQ(0, sp.exit_status());
        EXPECT_EQ("", sp.error_text());
        LOG(INFO) << "Normal case worked.";
      } else {
        CHECK(how == FailHow::TERM);
        // SIGTERM received by the child during setup should be consumed and
        // ignored.
        ASSERT_TRUE(sp.Start());
        {
          std::string output;
          ASSERT_EQ(0, sp.Communicate(&output));
          EXPECT_EQ("Hello, World!\n", output);
        }
        EXPECT_EQ(0, sp.exit_status());
        EXPECT_EQ("", sp.error_text());
        LOG(INFO) << "SIGTERM was ignored.";
      }
    }
  }
}

TEST_F(SubProcessTest, CoreSchedShareFromDefaultNoOp) {
  SubProcess sp;
  EXPECT_EQ(sp.core_sched_errno(), 0);
  sp.SetProgram("/bin/true", {"true"});
  ASSERT_TRUE(sp.Start()) << sp.error_text();
  EXPECT_EQ(sp.core_sched_errno(), 0);
  ASSERT_TRUE(sp.Wait());
  EXPECT_EQ(sp.exit_status(), 0);

  sp.SetCoreSchedShareFrom(0, 0);
  ASSERT_TRUE(sp.Start()) << sp.error_text();
  EXPECT_EQ(sp.core_sched_errno(), 0);
  ASSERT_TRUE(sp.Wait());
  EXPECT_EQ(sp.exit_status(), 0);

  sp.SetCoreSchedShareFrom(-1, -1);
  ASSERT_TRUE(sp.Start()) << sp.error_text();
  EXPECT_EQ(sp.core_sched_errno(), 0);
  ASSERT_TRUE(sp.Wait());
  EXPECT_EQ(sp.exit_status(), 0);
}

#if defined(__linux__) && !defined(__ANDROID__)
namespace {

int GetCoreSchedCookie(pid_t tid, uint64_t* cookie) {
  alignas(8) uint64_t value = 0;
  if (prctl(PR_SCHED_CORE, PR_SCHED_CORE_GET, static_cast<uintptr_t>(tid),
            PR_SCHED_CORE_SCOPE_THREAD,
            reinterpret_cast<uintptr_t>(&value)) != 0) {
    return errno;
  }
  *cookie = value;
  return 0;
}

int CountOpenSocketFds() {
  DIR* dir = opendir("/proc/self/fd");
  if (dir == nullptr) return -1;
  int count = 0;
  char path[64];
  char target[32];
  while (struct dirent* entry = readdir(dir)) {
    if (entry->d_name[0] == '.') continue;
    const int n =
        snprintf(path, sizeof(path), "/proc/self/fd/%s", entry->d_name);
    if (n <= 0 || n >= static_cast<int>(sizeof(path))) continue;
    const ssize_t len = readlink(path, target, sizeof(target));
    if (len >= 8 && memcmp(target, "socket:[", 8) == 0) {
      ++count;
    }
  }
  closedir(dir);
  return count;
}

bool SigSetsEqual(const sigset_t& a, const sigset_t& b) {
  for (int sig = 1; sig < NSIG; ++sig) {
    if (sigismember(&a, sig) != sigismember(&b, sig)) {
      return false;
    }
  }
  return true;
}

}  // namespace

TEST_F(SubProcessTest, CoreSchedShareFromInheritsCookieAndResetsParent) {
  const pid_t self_pid = getpid();
  uint64_t main_cookie = 0;
  int probe_err = GetCoreSchedCookie(self_pid, &main_cookie);
  thread::Options thread_options;
  thread_options.set_joinable(true);

  if (probe_err == ENODEV) {
    ClosureThread worker(thread_options, "CoreSchedEnodevWorker", [&]() {
      SubProcess sp;
      sp.SetProgram("/bin/true", {"true"});
      sp.SetCoreSchedShareFrom(GetTID(), self_pid);
      ASSERT_TRUE(sp.Start()) << sp.error_text();
      EXPECT_EQ(sp.core_sched_errno(), ENODEV);
      ASSERT_TRUE(sp.Wait());
      EXPECT_EQ(sp.exit_status(), 0);
    });
    worker.Start();
    worker.Join();
    return;
  }
  if (probe_err != 0) {
    GTEST_SKIP() << "PR_SCHED_CORE unavailable: " << base::StrError(probe_err);
  }

  absl::Notification ready;
  absl::Notification done;
  pid_t helper_tid = 0;
  uint64_t helper_cookie = 0;
  int create_err = 0;
  ClosureThread helper(thread_options, "CoreSchedHelper", [&]() {
    helper_tid = GetTID();
    if (prctl(PR_SCHED_CORE, PR_SCHED_CORE_CREATE, 0,
              PR_SCHED_CORE_SCOPE_THREAD, 0) != 0) {
      create_err = errno;
    } else {
      create_err = GetCoreSchedCookie(0, &helper_cookie);
    }
    ready.Notify();
    done.WaitForNotification();
    if (create_err == 0) {
      prctl(PR_SCHED_CORE, PR_SCHED_CORE_SHARE_FROM,
            static_cast<uintptr_t>(self_pid), PR_SCHED_CORE_SCOPE_THREAD, 0);
    }
  });
  helper.Start();
  absl::Cleanup stop_helper = [&]() {
    done.Notify();
    helper.Join();
  };
  ready.WaitForNotification();
  if (create_err != 0) {
    GTEST_SKIP() << "PR_SCHED_CORE_CREATE unavailable: "
                 << base::StrError(create_err);
  }
  ASSERT_NE(helper_cookie, 0u);
  ASSERT_NE(helper_cookie, main_cookie);

  // Run Start() from a worker thread so `self_pid` (the thread-group leader)
  // remains an unmodified thread holding `main_cookie`, matching how
  // multi-threaded callers reset the spawning worker thread after fork/clone.
  ClosureThread spawner(thread_options, "CoreSchedSpawner", [&]() {
    ASSERT_NE(GetTID(), self_pid);
    for (pid_t reset_tid : {self_pid, static_cast<pid_t>(0)}) {
      SubProcess sp;
      sp.SetChannelAction(CHAN_STDIN, ACTION_PIPE);
      sp.SetProgram("/bin/cat", {"cat"});
      sp.SetCoreSchedShareFrom(helper_tid, reset_tid);
      ASSERT_TRUE(sp.Start()) << sp.error_text();
      EXPECT_EQ(sp.core_sched_errno(), 0);

      uint64_t parent_cookie_after = 0;
      ASSERT_EQ(GetCoreSchedCookie(0, &parent_cookie_after), 0);
      EXPECT_EQ(parent_cookie_after, main_cookie);
      EXPECT_NE(parent_cookie_after, helper_cookie);

      uint64_t child_cookie = 0;
      ASSERT_EQ(GetCoreSchedCookie(sp.pid(), &child_cookie), 0);
      EXPECT_EQ(child_cookie, helper_cookie);

      sp.Close(CHAN_STDIN);
      ASSERT_TRUE(sp.Wait());
      EXPECT_EQ(sp.exit_status(), 0);
    }
  });
  spawner.Start();
  spawner.Join();
}

TEST_F(SubProcessTest, CoreSchedShareFromRejectsSelfResetTid) {
  const pid_t self_tid = GetTID();
  const int baseline_sockets = CountOpenSocketFds();
  ASSERT_GE(baseline_sockets, 0);

  sigset_t mask_before;
  ASSERT_EQ(sigprocmask(SIG_SETMASK, nullptr, &mask_before), 0);

  uint64_t cookie_before = 0;
  const int probe_err = GetCoreSchedCookie(0, &cookie_before);

  const pid_t distinct_from_tid = self_tid == std::numeric_limits<pid_t>::max()
                                      ? self_tid - 1
                                      : std::numeric_limits<pid_t>::max();
  std::vector<pid_t> self_reset_tids = {self_tid};
  if (self_tid == getpid()) {
    self_reset_tids.push_back(0);
  }

  for (int i = 0; i < 16; ++i) {
    for (pid_t reset_tid : self_reset_tids) {
      SubProcess sp;
      sp.SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
      sp.SetProgram("/bin/true", {"true"});
      int pipe_fds[2];
      ASSERT_EQ(pipe(pipe_fds), 0);
      sp.SetChannelFD(CHAN_STDERR, pipe_fds[1]);
      sp.SetCoreSchedShareFrom(distinct_from_tid, reset_tid);
      const bool started = sp.Start();
      const int start_errno = errno;
      EXPECT_FALSE(started);
      EXPECT_EQ(start_errno, EINVAL);
      EXPECT_EQ(sp.core_sched_errno(), EINVAL);
      EXPECT_THAT(sp.error_text(), HasSubstr("distinct from calling thread"));
      EXPECT_FALSE(sp.running());
      EXPECT_EQ(fcntl(pipe_fds[1], F_GETFD), -1);
      EXPECT_EQ(errno, EBADF);
      close(pipe_fds[0]);

      sigset_t mask_after;
      ASSERT_EQ(sigprocmask(SIG_SETMASK, nullptr, &mask_after), 0);
      EXPECT_TRUE(SigSetsEqual(mask_before, mask_after));
    }
  }

  if (probe_err == 0) {
    uint64_t cookie_after = 0;
    ASSERT_EQ(GetCoreSchedCookie(0, &cookie_after), 0);
    EXPECT_EQ(cookie_after, cookie_before);
  }
  EXPECT_LT(CountOpenSocketFds(), baseline_sockets + 16);
}

TEST_F(SubProcessTest, CoreSchedShareFromPullFailureAbortsWithoutLeakingFds) {
  uint64_t cookie = 0;
  int probe_err = GetCoreSchedCookie(0, &cookie);
  if (probe_err != 0) {
    GTEST_SKIP() << "PR_SCHED_CORE unavailable: " << base::StrError(probe_err);
  }

  const int baseline_sockets = CountOpenSocketFds();
  ASSERT_GE(baseline_sockets, 0);

  const pid_t self_pid = getpid();
  const pid_t invalid_tid = std::numeric_limits<pid_t>::max();
  thread::Options thread_options;
  thread_options.set_joinable(true);
  ClosureThread spawner(thread_options, "CoreSchedPullFailSpawner", [&]() {
    sigset_t mask_before;
    ASSERT_EQ(sigprocmask(SIG_SETMASK, nullptr, &mask_before), 0);

    SubProcess sp;
    sp.SetChannelAction(CHAN_STDOUT, ACTION_PIPE);
    sp.SetProgram("/bin/true", {"true"});
    sp.SetCoreSchedShareFrom(invalid_tid, self_pid);

    for (int i = 0; i < 64; ++i) {
      int pipe_fds[2];
      ASSERT_EQ(pipe(pipe_fds), 0);
      sp.SetChannelFD(CHAN_STDERR, pipe_fds[1]);
      const bool started = sp.Start();
      const int start_errno = errno;
      EXPECT_FALSE(started);
      EXPECT_EQ(start_errno, ESRCH);
      EXPECT_EQ(sp.core_sched_errno(), ESRCH);
      EXPECT_THAT(sp.error_text(), HasSubstr("PR_SCHED_CORE"));
      EXPECT_FALSE(sp.running());
      EXPECT_EQ(sp.exit_status(), SubProcess::kExecFailed);
      EXPECT_EQ(fcntl(pipe_fds[1], F_GETFD), -1);
      EXPECT_EQ(errno, EBADF);
      close(pipe_fds[0]);

      sigset_t mask_after;
      ASSERT_EQ(sigprocmask(SIG_SETMASK, nullptr, &mask_after), 0);
      EXPECT_TRUE(SigSetsEqual(mask_before, mask_after));
    }

    int reuse_pipe[2];
    ASSERT_EQ(pipe(reuse_pipe), 0);
    sp.SetChannelFD(CHAN_STDERR, reuse_pipe[1]);
    sp.SetCoreSchedShareFrom(0, 0);
    ASSERT_TRUE(sp.Start()) << sp.error_text();
    EXPECT_EQ(sp.core_sched_errno(), 0);
    EXPECT_THAT(sp.error_text(), IsEmpty());
    ASSERT_TRUE(sp.Wait());
    EXPECT_EQ(sp.exit_status(), 0);
    close(reuse_pipe[0]);
  });
  spawner.Start();
  spawner.Join();

  EXPECT_LT(CountOpenSocketFds(), baseline_sockets + 16);
}

TEST_F(SubProcessTest, CoreSchedShareFromRejectsInvalidAndTaintedResetTid) {
  const pid_t self_pid = getpid();
  uint64_t main_cookie = 0;
  const int probe_err = GetCoreSchedCookie(self_pid, &main_cookie);
  if (probe_err != 0) {
    GTEST_SKIP() << "PR_SCHED_CORE unavailable: " << base::StrError(probe_err);
  }

  thread::Options thread_options;
  thread_options.set_joinable(true);

  absl::Notification ready;
  absl::Notification done;
  pid_t tainted_tid = 0;
  int create_err = 0;
  ClosureThread tainted(thread_options, "CoreSchedTaintedReset", [&]() {
    tainted_tid = GetTID();
    if (prctl(PR_SCHED_CORE, PR_SCHED_CORE_CREATE, 0,
              PR_SCHED_CORE_SCOPE_THREAD, 0) != 0) {
      create_err = errno;
    }
    ready.Notify();
    done.WaitForNotification();
    if (create_err == 0) {
      prctl(PR_SCHED_CORE, PR_SCHED_CORE_SHARE_FROM,
            static_cast<uintptr_t>(self_pid), PR_SCHED_CORE_SCOPE_THREAD, 0);
    }
  });
  tainted.Start();
  absl::Cleanup stop_tainted = [&]() {
    done.Notify();
    tainted.Join();
  };
  ready.WaitForNotification();
  if (create_err != 0) {
    GTEST_SKIP() << "PR_SCHED_CORE_CREATE unavailable: "
                 << base::StrError(create_err);
  }

  ClosureThread spawner(thread_options, "CoreSchedResetValidation", [&]() {
    sigset_t mask_before;
    ASSERT_EQ(sigprocmask(SIG_SETMASK, nullptr, &mask_before), 0);

    // 1. effective_reset_tid == from_tid is rejected with EINVAL pre-pull.
    {
      SubProcess sp;
      sp.SetProgram("/bin/true", {"true"});
      sp.SetCoreSchedShareFrom(self_pid, self_pid);
      const bool started = sp.Start();
      const int start_errno = errno;
      EXPECT_FALSE(started);
      EXPECT_EQ(start_errno, EINVAL);
      EXPECT_EQ(sp.core_sched_errno(), EINVAL);
      EXPECT_THAT(sp.error_text(), HasSubstr("distinct from from_tid"));
      EXPECT_FALSE(sp.running());
    }

    // 2. Nonexistent reset_tid aborts pre-pull with ESRCH (no child spawned,
    // no parent crash, no fallback to getpid()).
    {
      SubProcess sp;
      sp.SetProgram("/bin/true", {"true"});
      sp.SetCoreSchedShareFrom(tainted_tid, std::numeric_limits<pid_t>::max());
      const bool started = sp.Start();
      const int start_errno = errno;
      EXPECT_FALSE(started);
      EXPECT_EQ(start_errno, ESRCH);
      EXPECT_EQ(sp.core_sched_errno(), ESRCH);
      EXPECT_THAT(sp.error_text(), HasSubstr("PR_SCHED_CORE_GET, reset_tid"));
      EXPECT_FALSE(sp.running());
    }

    // 3. Tainted reset_tid (non-zero cookie != caller baseline) is rejected
    // pre-pull with EINVAL without changing the caller's cookie.
    {
      SubProcess sp;
      sp.SetProgram("/bin/true", {"true"});
      sp.SetCoreSchedShareFrom(self_pid, tainted_tid);
      const bool started = sp.Start();
      const int start_errno = errno;
      EXPECT_FALSE(started);
      EXPECT_EQ(start_errno, EINVAL);
      EXPECT_EQ(sp.core_sched_errno(), EINVAL);
      EXPECT_THAT(sp.error_text(), HasSubstr("does not match baseline"));
      EXPECT_FALSE(sp.running());
    }

    // 4. Sharing from a thread holding the same non-zero baseline cookie
    // succeeds symmetrically with cookie-0 hosts.
    {
      PCHECK(prctl(PR_SCHED_CORE, PR_SCHED_CORE_SHARE_FROM,
                   static_cast<uintptr_t>(tainted_tid),
                   PR_SCHED_CORE_SCOPE_THREAD, 0) == 0);
      uint64_t shared_cookie = 0;
      ASSERT_EQ(GetCoreSchedCookie(0, &shared_cookie), 0);
      ASSERT_NE(shared_cookie, 0u);

      SubProcess sp;
      sp.SetProgram("/bin/true", {"true"});
      sp.SetCoreSchedShareFrom(GetTID(), tainted_tid);
      ASSERT_TRUE(sp.Start()) << sp.error_text();
      EXPECT_EQ(sp.core_sched_errno(), 0);
      ASSERT_TRUE(sp.Wait());
      EXPECT_EQ(sp.exit_status(), 0);

      uint64_t after_shared = 0;
      ASSERT_EQ(GetCoreSchedCookie(0, &after_shared), 0);
      EXPECT_EQ(after_shared, shared_cookie);

      PCHECK(prctl(PR_SCHED_CORE, PR_SCHED_CORE_SHARE_FROM,
                   static_cast<uintptr_t>(self_pid), PR_SCHED_CORE_SCOPE_THREAD,
                   0) == 0);
    }

    // 5. An isolated calling thread (holding its own non-zero cookie) cannot
    // reset from self_pid (even when main_cookie == 0), preventing silent
    // stripping of the caller's pre-existing core-scheduling isolation.
    {
      PCHECK(prctl(PR_SCHED_CORE, PR_SCHED_CORE_CREATE, 0,
                   PR_SCHED_CORE_SCOPE_THREAD, 0) == 0);
      uint64_t isolated_cookie = 0;
      ASSERT_EQ(GetCoreSchedCookie(0, &isolated_cookie), 0);
      ASSERT_NE(isolated_cookie, 0u);
      ASSERT_NE(isolated_cookie, main_cookie);

      for (pid_t reset_tid : {static_cast<pid_t>(0), self_pid}) {
        SubProcess sp;
        sp.SetProgram("/bin/true", {"true"});
        sp.SetCoreSchedShareFrom(tainted_tid, reset_tid);
        const bool started = sp.Start();
        const int start_errno = errno;
        EXPECT_FALSE(started);
        EXPECT_EQ(start_errno, EINVAL);
        EXPECT_EQ(sp.core_sched_errno(), EINVAL);
        EXPECT_THAT(sp.error_text(), HasSubstr("does not match baseline"));
        EXPECT_FALSE(sp.running());
      }

      uint64_t isolated_after = 0;
      ASSERT_EQ(GetCoreSchedCookie(0, &isolated_after), 0);
      EXPECT_EQ(isolated_after, isolated_cookie);

      PCHECK(prctl(PR_SCHED_CORE, PR_SCHED_CORE_SHARE_FROM,
                   static_cast<uintptr_t>(self_pid), PR_SCHED_CORE_SCOPE_THREAD,
                   0) == 0);
    }

    uint64_t cookie_after = 0;
    ASSERT_EQ(GetCoreSchedCookie(0, &cookie_after), 0);
    EXPECT_EQ(cookie_after, main_cookie);

    sigset_t mask_after;
    ASSERT_EQ(sigprocmask(SIG_SETMASK, nullptr, &mask_after), 0);
    EXPECT_TRUE(SigSetsEqual(mask_before, mask_after));
  });
  spawner.Start();
  spawner.Join();
}

namespace {

class CoreSchedResetHookSubProcess : public SubProcess {
 public:
  explicit CoreSchedResetHookSubProcess(std::function<void()> hook)
      : hook_(std::move(hook)) {}

 protected:
  void TEST_AfterForkBeforeCoreSchedReset() override {
    if (hook_) {
      hook_();
    }
  }

 private:
  std::function<void()> hook_;
};

}  // namespace

using SubProcessCoreSchedDeathTest = SubProcessTest;

TEST_F(SubProcessCoreSchedDeathTest, ResetFailureKillsProcess) {
  uint64_t cookie = 0;
  int probe_err = GetCoreSchedCookie(0, &cookie);
  if (probe_err != 0) {
    GTEST_SKIP() << "PR_SCHED_CORE unavailable: " << base::StrError(probe_err);
  }
  ASSERT_EXIT(
      {
        absl::Notification from_ready;
        absl::Notification from_done;
        absl::Notification reset_ready;
        absl::Notification let_reset_exit;
        pid_t helper_tid = 0;
        pid_t reset_tid = 0;
        thread::Options thread_options;
        thread_options.set_joinable(true);
        ClosureThread helper(thread_options, "CoreSchedDeathHelper", [&]() {
          helper_tid = GetTID();
          PCHECK(prctl(PR_SCHED_CORE, PR_SCHED_CORE_CREATE, 0,
                       PR_SCHED_CORE_SCOPE_THREAD, 0) == 0);
          from_ready.Notify();
          from_done.WaitForNotification();
        });
        ClosureThread reset_helper(thread_options, "CoreSchedDeathReset",
                                   [&]() {
                                     reset_tid = GetTID();
                                     reset_ready.Notify();
                                     let_reset_exit.WaitForNotification();
                                   });
        helper.Start();
        reset_helper.Start();
        from_ready.WaitForNotification();
        reset_ready.WaitForNotification();

        CoreSchedResetHookSubProcess sp([&]() {
          let_reset_exit.Notify();
          reset_helper.Join();
          uint64_t tmp = 0;
          while (GetCoreSchedCookie(reset_tid, &tmp) == 0) {
            sched_yield();
          }
        });
        sp.SetProgram("/bin/true", {"true"});
        sp.SetCoreSchedShareFrom(helper_tid, reset_tid);
        sp.Start();
        from_done.Notify();
        helper.Join();
        _exit(0);
      },
      ::testing::KilledBySignal(SIGKILL),
      "Failed to reset parent core scheduling cookie after fork/clone");
}

TEST_F(SubProcessCoreSchedDeathTest, ResetCookieMismatchKillsProcess) {
  uint64_t cookie = 0;
  int probe_err = GetCoreSchedCookie(0, &cookie);
  if (probe_err != 0) {
    GTEST_SKIP() << "PR_SCHED_CORE unavailable: " << base::StrError(probe_err);
  }
  ASSERT_EXIT(
      {
        absl::Notification from_ready;
        absl::Notification from_done;
        absl::Notification reset_ready;
        absl::Notification taint_reset;
        absl::Notification reset_tainted;
        pid_t helper_tid = 0;
        pid_t reset_tid = 0;
        thread::Options thread_options;
        thread_options.set_joinable(true);
        ClosureThread helper(thread_options, "CoreSchedMismatchHelper", [&]() {
          helper_tid = GetTID();
          PCHECK(prctl(PR_SCHED_CORE, PR_SCHED_CORE_CREATE, 0,
                       PR_SCHED_CORE_SCOPE_THREAD, 0) == 0);
          from_ready.Notify();
          from_done.WaitForNotification();
        });
        ClosureThread reset_helper(
            thread_options, "CoreSchedMismatchReset", [&]() {
              reset_tid = GetTID();
              reset_ready.Notify();
              taint_reset.WaitForNotification();
              PCHECK(prctl(PR_SCHED_CORE, PR_SCHED_CORE_CREATE, 0,
                           PR_SCHED_CORE_SCOPE_THREAD, 0) == 0);
              reset_tainted.Notify();
              from_done.WaitForNotification();
            });
        helper.Start();
        reset_helper.Start();
        from_ready.WaitForNotification();
        reset_ready.WaitForNotification();

        CoreSchedResetHookSubProcess sp([&]() {
          taint_reset.Notify();
          reset_tainted.WaitForNotification();
        });
        sp.SetProgram("/bin/true", {"true"});
        sp.SetCoreSchedShareFrom(helper_tid, reset_tid);
        sp.Start();
        from_done.Notify();
        helper.Join();
        reset_helper.Join();
        _exit(0);
      },
      ::testing::KilledBySignal(SIGKILL),
      "Failed to reset parent core scheduling cookie after fork/clone");
}
#endif
