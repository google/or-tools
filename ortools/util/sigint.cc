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

#include "ortools/util/sigint.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>
#if !defined(_WIN32)
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>

#include <cerrno>
#endif

#include "absl/log/log.h"
#include "ortools/base/macros/os_support.h"

#if defined(ORTOOLS_TARGET_OS_SUPPORTS_THREADS)
static_assert(operations_research::kTargetOsSupportsThreads);

namespace operations_research {

namespace {

using SignalHandler = void (*)(int);

struct CallbackEntry {
  const void* key = nullptr;
  uint64_t generation = 0;
  std::function<void()> callback;
  std::vector<std::thread::id> in_flight_threads;
};

struct SignalRegistry {
  std::mutex mutex;
  std::condition_variable cv;
  // The OS-level handler this registry installed. Kept after unregister so
  // that a queued signal dropped by the dispatcher can tell whether the
  // current disposition is still ours (see RunLatestCallback).
  SignalHandler installed_handler = nullptr;
#if !defined(_WIN32)
  struct sigaction previous_action{};
  bool os_handler_installed = false;
  uint64_t fork_epoch = 0;
#else
  SignalHandler previous_handler = SIG_ERR;
#endif
  std::vector<std::shared_ptr<CallbackEntry>> callbacks;
};

std::atomic<uint64_t> g_active_sigint_generation{0};
std::atomic<uint64_t> g_active_sigterm_generation{0};
#if !defined(_WIN32)
std::atomic<uint64_t> g_fork_epoch{0};
std::atomic<int> g_sigint_presses{0};
#endif

std::atomic<uint64_t>& GetActiveGeneration(int sig) {
  return sig == SIGINT ? g_active_sigint_generation
                       : g_active_sigterm_generation;
}

SignalRegistry& GetSignalRegistry(int sig) {
  static auto* const sigint_registry = new SignalRegistry();
  static auto* const sigterm_registry = new SignalRegistry();
  return sig == SIGINT ? *sigint_registry : *sigterm_registry;
}

#if !defined(_WIN32)
void PurgeStaleCallbacksAfterFork(SignalRegistry& registry) {
  const uint64_t epoch = g_fork_epoch.load(std::memory_order_acquire);
  if (registry.fork_epoch != epoch) {
    registry.callbacks.clear();
    registry.fork_epoch = epoch;
  }
}

// Returns true iff the current OS disposition for `sig` is exactly
// `handler`. A disposition installed by the embedding application (or by
// another copy of this library) after we registered compares unequal, as
// does an SA_SIGINFO handler.
bool CurrentDispositionIs(int sig, SignalHandler handler) {
  struct sigaction current {};
  if (sigaction(sig, nullptr, &current) != 0) return false;
  return current.sa_handler == handler;
}

// Restores the disposition captured at registration time, but only if the
// current disposition is still the handler this registry installed. If the
// embedding application replaced the handler while a solve was running,
// restoring the captured disposition would silently clobber the
// application's handler (in the worst case restoring a stale SIG_IGN, so
// the process would ignore SIGTERM). In that case the application's
// disposition is left untouched. The check and the restore are not atomic
// with respect to a concurrent sigaction() from another thread; that race
// is inherent to process-wide signal dispositions and is unchanged.
void RestorePreviousDispositionIfStillInstalled(int sig,
                                                SignalRegistry& registry) {
  if (!registry.os_handler_installed) return;
  if (CurrentDispositionIs(sig, registry.installed_handler)) {
    sigaction(sig, &registry.previous_action, nullptr);
  }
  registry.os_handler_installed = false;
}
#endif

void RunLatestCallback(int sig, uint64_t generation, bool check_generation,
                       SignalHandler os_handler) {
  std::shared_ptr<CallbackEntry> entry;
  std::function<void()> callback;
  bool redeliver_to_current_disposition = false;
  SignalHandler installed_handler = nullptr;
  const std::thread::id self = std::this_thread::get_id();
  {
    SignalRegistry& registry = GetSignalRegistry(sig);
    std::lock_guard<std::mutex> lock(registry.mutex);
#if !defined(_WIN32)
    PurgeStaleCallbacksAfterFork(registry);
#endif
    installed_handler = registry.installed_handler;
    if (registry.callbacks.empty()) {
      // A signal that was queued while a callback was registered, but is
      // only dequeued after the last callback unregistered, must not be
      // silently dropped: the process received it and nobody handled it.
      redeliver_to_current_disposition = check_generation;
    } else {
#if defined(_WIN32)
      signal(sig, os_handler);
#else
      (void)os_handler;
#endif
      const auto& top = registry.callbacks.back();
      if (check_generation && top->generation != generation) {
        redeliver_to_current_disposition = true;
      } else {
        entry = top;
        callback = top->callback;
        entry->in_flight_threads.push_back(self);
      }
    }
  }
  if (redeliver_to_current_disposition) {
#if !defined(_WIN32)
    // Re-raise so the signal reaches whoever owns the disposition now:
    // the restored previous handler, a handler the application installed
    // during the solve, SIG_DFL, or SIG_IGN. If the current disposition is
    // still this registry's own handler, re-raising would just queue the
    // same stale message again, so the signal is dropped in that case
    // (the previous handler could not be restored, e.g. another copy of
    // this library owns the disposition but has no callback registered).
    if (installed_handler != nullptr &&
        !CurrentDispositionIs(sig, installed_handler)) {
      raise(sig);
    }
#else
    (void)installed_handler;
#endif
    return;
  }
  if (entry == nullptr) return;
  if (callback != nullptr) callback();
  {
    SignalRegistry& registry = GetSignalRegistry(sig);
    std::lock_guard<std::mutex> lock(registry.mutex);
    const auto it = std::find(entry->in_flight_threads.begin(),
                              entry->in_flight_threads.end(), self);
    if (it != entry->in_flight_threads.end()) {
      entry->in_flight_threads.erase(it);
    }
    registry.cv.notify_all();
  }
}

#if !defined(_WIN32)
struct SignalMessage {
  int64_t sig = 0;
  uint64_t generation = 0;
};

std::atomic<int> g_signal_pipe_read_fd{-1};
std::atomic<int> g_signal_pipe_write_fd{-1};

std::mutex& GetDispatcherMutex() {
  static auto* const mu = new std::mutex();
  return *mu;
}

void LockAllForFork() {
  GetDispatcherMutex().lock();
  GetSignalRegistry(SIGINT).mutex.lock();
  GetSignalRegistry(SIGTERM).mutex.lock();
}

void UnlockAllInParent() {
  GetSignalRegistry(SIGTERM).mutex.unlock();
  GetSignalRegistry(SIGINT).mutex.unlock();
  GetDispatcherMutex().unlock();
}

void ResetRegistryInChild(int sig) {
  SignalRegistry& registry = GetSignalRegistry(sig);
  GetActiveGeneration(sig).store(0, std::memory_order_release);
  RestorePreviousDispositionIfStillInstalled(sig, registry);
}

void ResetAllInChild() {
  g_fork_epoch.fetch_add(1, std::memory_order_release);
  g_sigint_presses.store(0, std::memory_order_release);
  ResetRegistryInChild(SIGTERM);
  ResetRegistryInChild(SIGINT);
  const int wfd =
      g_signal_pipe_write_fd.exchange(-1, std::memory_order_acq_rel);
  const int rfd = g_signal_pipe_read_fd.exchange(-1, std::memory_order_acq_rel);
  if (wfd >= 0) close(wfd);
  if (rfd >= 0) close(rfd);
  GetSignalRegistry(SIGTERM).mutex.unlock();
  GetSignalRegistry(SIGINT).mutex.unlock();
  GetDispatcherMutex().unlock();
}

bool EnsureSignalDispatcherStarted() {
  std::lock_guard<std::mutex> lock(GetDispatcherMutex());
  if (g_signal_pipe_write_fd.load(std::memory_order_acquire) >= 0) {
    return true;
  }
  // Ensure registries are constructed before installing atfork handlers.
  (void)GetSignalRegistry(SIGINT);
  (void)GetSignalRegistry(SIGTERM);
  static const bool atfork_registered = []() {
    pthread_atfork(&LockAllForFork, &UnlockAllInParent, &ResetAllInChild);
    return true;
  }();
  (void)atfork_registered;
  int fds[2];
  if (pipe(fds) != 0) return false;
  for (const int fd : fds) {
    const int fd_flags = fcntl(fd, F_GETFD);
    if (fd_flags >= 0) fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC);
  }
  const int write_flags = fcntl(fds[1], F_GETFL);
  if (write_flags >= 0) fcntl(fds[1], F_SETFL, write_flags | O_NONBLOCK);
  try {
    std::thread([read_fd = fds[0]]() {
      SignalMessage msg{};
      while (true) {
        const ssize_t n = read(read_fd, &msg, sizeof(msg));
        if (n == static_cast<ssize_t>(sizeof(msg))) {
          RunLatestCallback(static_cast<int>(msg.sig), msg.generation, true,
                            nullptr);
        } else if (n < 0 && errno == EINTR) {
          continue;
        } else {
          break;
        }
      }
    }).detach();
  } catch (...) {
    close(fds[0]);
    close(fds[1]);
    return false;
  }
  g_signal_pipe_read_fd.store(fds[0], std::memory_order_release);
  g_signal_pipe_write_fd.store(fds[1], std::memory_order_release);
  return true;
}
#endif

bool RegisterSignalCallback(int sig, const void* key,
                            std::function<void()> callback,
                            SignalHandler os_handler) {
#if !defined(_WIN32)
  if (!EnsureSignalDispatcherStarted()) return false;
#endif
  static std::atomic<uint64_t> next_generation{1};
  const uint64_t generation =
      next_generation.fetch_add(1, std::memory_order_relaxed);
  SignalRegistry& registry = GetSignalRegistry(sig);
  std::lock_guard<std::mutex> lock(registry.mutex);
#if !defined(_WIN32)
  PurgeStaleCallbacksAfterFork(registry);
  if (sig == SIGINT) {
    g_sigint_presses.store(0, std::memory_order_release);
  }
#endif
  for (auto& entry : registry.callbacks) {
    if (entry->key == key) {
      entry->callback = std::move(callback);
      entry->generation = generation;
      if (entry == registry.callbacks.back()) {
        GetActiveGeneration(sig).store(generation, std::memory_order_release);
      }
      return true;
    }
  }
  auto entry = std::make_shared<CallbackEntry>();
  entry->key = key;
  entry->generation = generation;
  entry->callback = std::move(callback);
  const bool was_empty = registry.callbacks.empty();
  registry.callbacks.push_back(std::move(entry));
  GetActiveGeneration(sig).store(generation, std::memory_order_release);
  if (was_empty) {
#if !defined(_WIN32)
    struct sigaction new_action{};
    new_action.sa_handler = os_handler;
    sigemptyset(&new_action.sa_mask);
    new_action.sa_flags = 0;
    if (sigaction(sig, &new_action, &registry.previous_action) != 0) {
      registry.callbacks.pop_back();
      GetActiveGeneration(sig).store(0, std::memory_order_release);
      return false;
    }
    registry.os_handler_installed = true;
    registry.installed_handler = os_handler;
#else
    const SignalHandler prev = signal(sig, os_handler);
    if (prev == SIG_ERR) {
      registry.callbacks.pop_back();
      GetActiveGeneration(sig).store(0, std::memory_order_release);
      return false;
    }
    registry.previous_handler = prev;
    registry.installed_handler = os_handler;
#endif
  }
  return true;
}

void UnregisterSignalCallback(int sig, const void* key) {
  SignalRegistry& registry = GetSignalRegistry(sig);
  std::unique_lock<std::mutex> lock(registry.mutex);
#if !defined(_WIN32)
  PurgeStaleCallbacksAfterFork(registry);
#endif
  const auto it =
      std::find_if(registry.callbacks.begin(), registry.callbacks.end(),
                   [key](const auto& entry) { return entry->key == key; });
  if (it == registry.callbacks.end()) return;
  std::shared_ptr<CallbackEntry> entry = std::move(*it);
  registry.callbacks.erase(it);
#if !defined(_WIN32)
  if (sig == SIGINT) {
    g_sigint_presses.store(0, std::memory_order_release);
  }
#endif
  if (registry.callbacks.empty()) {
    GetActiveGeneration(sig).store(0, std::memory_order_release);
#if !defined(_WIN32)
    RestorePreviousDispositionIfStillInstalled(sig, registry);
#else
    // Windows has no non-destructive way to query the current disposition
    // through signal(), so the POSIX guard above is not replicated here.
    signal(sig, registry.previous_handler);
    registry.previous_handler = SIG_ERR;
#endif
  } else {
    GetActiveGeneration(sig).store(registry.callbacks.back()->generation,
                                   std::memory_order_release);
  }
  const std::thread::id self = std::this_thread::get_id();
  registry.cv.wait(lock, [&]() {
    return std::all_of(entry->in_flight_threads.begin(),
                       entry->in_flight_threads.end(),
                       [self](std::thread::id id) { return id == self; });
  });
}

void DispatchSignalCallback(int sig, SignalHandler os_handler) {
#if !defined(_WIN32)
  (void)os_handler;
  const int saved_errno = errno;
  const uint64_t generation =
      GetActiveGeneration(sig).load(std::memory_order_acquire);
  if (generation == 0) {
    errno = saved_errno;
    return;
  }
  if (sig == SIGINT &&
      g_sigint_presses.fetch_add(1, std::memory_order_relaxed) + 1 >= 3) {
    _exit(EXIT_FAILURE);
  }
  const int fd = g_signal_pipe_write_fd.load(std::memory_order_acquire);
  if (fd >= 0) {
    SignalMessage msg{};
    msg.sig = sig;
    msg.generation = generation;
    const ssize_t written = write(fd, &msg, sizeof(msg));
    (void)written;
  }
  errno = saved_errno;
#else
  RunLatestCallback(sig, 0, false, os_handler);
#endif
}

}  // namespace

void SigintHandler::Register(const std::function<void()>& f) {
  // The press count is per registration (i.e. per solve), not per handler
  // object: a handler object reused across successive solves must not carry
  // presses over, or one press in each of three solves would terminate the
  // process on the first press of the third solve. This matches
  // g_sigint_presses, which is already reset on register/unregister.
  num_calls_.store(0, std::memory_order_release);
  const auto handler = [this, f]() -> void {
    const int num_calls = ++num_calls_;
    if (num_calls < 3) {
      LOG(INFO)
          << "^C pressed " << num_calls << " times. "
          << "Interrupting the solver. Press 3 times to force termination.";
      if (num_calls == 1) f();
    } else if (num_calls == 3) {
      LOG(INFO) << "^C pressed 3 times. Forcing termination.";
      exit(EXIT_FAILURE);
    } else {
      // Another thread is already running exit(), do nothing.
    }
  };
  handler_is_registered_ =
      RegisterSignalCallback(SIGINT, this, handler, &SigHandler);
  if (!handler_is_registered_) {
    LOG(WARNING) << "Failed to register SIGINT (^C) handler.";
  }
}

// This method will be called by the system after the SIGINT signal.
// The parameter is the signal received.
void SigintHandler::SigHandler(int) {
  DispatchSignalCallback(SIGINT, &SigHandler);
}

// Unregister the signal handlers.
SigintHandler::~SigintHandler() {
  if (handler_is_registered_) {
    UnregisterSignalCallback(SIGINT, this);
  }
}

void SigtermHandler::Register(const std::function<void()>& f) {
  const auto handler = [f]() -> void { f(); };
  handler_is_registered_ =
      RegisterSignalCallback(SIGTERM, this, handler, &SigHandler);
  if (!handler_is_registered_) {
    LOG(WARNING) << "Failed to register SIGTERM handler.";
  }
}

// This method will be called by the system after the SIGTERM signal.
// The parameter is the signal received.
void SigtermHandler::SigHandler(int) {
  DispatchSignalCallback(SIGTERM, &SigHandler);
}

// Unregister the signal handlers.
SigtermHandler::~SigtermHandler() {
  if (handler_is_registered_) {
    UnregisterSignalCallback(SIGTERM, this);
  }
}

}  // namespace operations_research

#else
static_assert(!operations_research::kTargetOsSupportsThreads);
#endif  // defined(ORTOOLS_TARGET_OS_SUPPORTS_THREADS)
