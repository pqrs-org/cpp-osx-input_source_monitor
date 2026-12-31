#include <Carbon/Carbon.h>
#include <atomic>
#include <boost/ut.hpp>
#include <cerrno>
#include <chrono>
#include <crt_externs.h>
#include <csignal>
#include <cstdlib>
#include <future>
#include <memory>
#include <spawn.h>
#include <stdexcept>
#include <string_view>
#include <sys/resource.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace native {
int source = 1;
const void* observer = nullptr;
CFNotificationCallback callback = nullptr;
std::atomic<int> registrations{0}, removals{0}, queries{0};
std::atomic<bool> wrong_thread{false}, handler_running{false}, removed_during_handler{false};
void check_thread() {
  if (!pthread_main_np()) {
    wrong_thread = true;
  }
}
void add(CFNotificationCenterRef, const void* value, CFNotificationCallback function,
         CFStringRef, const void*, CFNotificationSuspensionBehavior) {
  check_thread();
  observer = value;
  callback = function;
  ++registrations;
}
void remove(CFNotificationCenterRef, const void* value, CFStringRef, const void*) {
  check_thread();
  if (value != observer || handler_running) {
    removed_during_handler = true;
  }
  observer = nullptr;
  callback = nullptr;
  ++removals;
}
TISInputSourceRef copy_source() {
  check_thread();
  ++queries;
  if (!source) {
    return nullptr;
  }
  // Real CF objects let CFEqual test equal content across separate snapshots.
  auto value = CFStringCreateMutable(kCFAllocatorDefault,
                                     0);
  CFStringAppendCString(value,
                        source == 1 ? "a" : "b",
                        kCFStringEncodingUTF8);
  return reinterpret_cast<TISInputSourceRef>(value);
}
void emit() {
  if (!callback) {
    std::abort();
  }
  callback(CFNotificationCenterGetDistributedCenter(),
           const_cast<void*>(observer),
           kTISNotifySelectedKeyboardInputSourceChanged,
           nullptr,
           nullptr);
}
} // namespace native

// Replace the native boundary without changing the logged-in user's input source.
#define CFNotificationCenterAddObserver native::add
#define CFNotificationCenterRemoveObserver native::remove
#define TISCopyCurrentKeyboardInputSource native::copy_source
#include <pqrs/osx/input_source_monitor.hpp>
#undef CFNotificationCenterAddObserver
#undef CFNotificationCenterRemoveObserver
#undef TISCopyCurrentKeyboardInputSource

namespace {
using namespace std::chrono_literals;
using monitor = pqrs::osx::input_source_monitor;

class test_client final : public pqrs::dispatcher::dispatcher_client {
public:
  explicit test_client(std::weak_ptr<pqrs::dispatcher::dispatcher> dispatcher)
      : dispatcher_client(std::move(dispatcher)) {}
  ~test_client() override { detach_from_dispatcher(); }
};

bool pump_until(const auto& predicate) {
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!predicate() && std::chrono::steady_clock::now() < deadline) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode,
                       0.01,
                       false);
  }
  return predicate();
}

void finish(std::future<void>& future) {
  if (!pump_until([&] {
        return future.wait_for(0ms) == std::future_status::ready;
      })) {
    std::abort();
  }
  future.get();
}

class test_context final {
public:
  test_context() {
    native::source = 1;
    native::registrations = native::removals = native::queries = 0;
    native::wrong_thread = native::handler_running = native::removed_during_handler = false;
  }
  ~test_context() {
    destroy();
    client_.reset();
    dispatcher->terminate();
  }

  void flush() {
    auto main_done = std::make_shared<std::promise<void>>();
    auto main_future = main_done->get_future();
    dispatch_async(dispatch_get_main_queue(),
                   ^{
                     main_done->set_value();
                   });
    finish(main_future);
    auto task = std::make_shared<std::promise<void>>();
    auto task_future = task->get_future();
    if (!client_->enqueue_to_dispatcher([task] {
          task->set_value();
        })) {
      throw std::runtime_error("test dispatcher rejected work");
    }
    finish(task_future);
  }

  void create(monitor::handlers handlers = {}) {
    auto result = monitor::make({.dispatcher = dispatcher,
                                 .handlers = std::move(handlers)});
    value = std::move(result.value());
  }

  void destroy() {
    if (value) {
      auto future = std::async(std::launch::async, [&] {
        value.reset();
      });
      finish(future);
    }
  }

  const std::shared_ptr<pqrs::dispatcher::hardware_time_source> time_source{std::make_shared<pqrs::dispatcher::hardware_time_source>()};
  const std::shared_ptr<pqrs::dispatcher::dispatcher> dispatcher{std::make_shared<pqrs::dispatcher::dispatcher>(time_source)};
  std::unique_ptr<monitor> value;

private:
  std::unique_ptr<test_client> client_{std::make_unique<test_client>(dispatcher)};
};
// Re-exec rather than fork a process that may already have GCD or dispatcher
// threads. A timeout distinguishes deadlock from the required SIGABRT.
struct child_result final {
  bool spawned{false};
  bool completed{false};
  int status{0};
};

child_result run_death_case(const char* executable, const char* mode) {
  char* arguments[]{const_cast<char*>(executable),
                    const_cast<char*>(mode),
                    nullptr};
  pid_t pid;
  if (posix_spawnp(&pid,
                   executable,
                   nullptr,
                   nullptr,
                   arguments,
                   *_NSGetEnviron()) != 0) {
    return {};
  }
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  int status = 0;
  while (std::chrono::steady_clock::now() < deadline) {
    if (waitpid(pid,
                &status,
                WNOHANG) == pid) {
      return {true,
              true,
              status};
    }
    std::this_thread::sleep_for(10ms);
  }
  kill(pid,
       SIGKILL);
  while (waitpid(pid,
                 &status,
                 0) < 0 &&
         errno == EINTR) {
  }
  return {true,
          false,
          status};
}

int run_death_case(std::string_view mode) {
  const rlimit no_core{0,
                       0};
  if (setrlimit(RLIMIT_CORE,
                &no_core) != 0) {
    return 80;
  }
  test_context context;
  if (mode == "--destroy-main-thread") {
    // Even queued startup must not allow destruction on the main thread.
    context.create();
    context.value.reset();
    std::_Exit(81);
  }
  if (mode == "--destroy-main-queue") {
    context.create();
    context.flush();
    auto state = &context;
    dispatch_async(dispatch_get_main_queue(),
                   ^{
                     state->value.reset();
                     std::_Exit(82);
                   });
    CFRunLoopRun();
    std::_Exit(83);
  }
  if (mode == "--destroy-with-main-queue-reader") {
    std::promise<void> entered, release, reading_main;
    auto entered_future = entered.get_future();
    auto release_future = release.get_future().share();
    auto reading_future = reading_main.get_future();
    context.create({.input_source_changed = [&](const auto&) {
      entered.set_value();
      release_future.wait();
      reading_main.set_value();
      dispatch_sync(dispatch_get_main_queue(),
                    ^{
                    });
    }});
    if (!pump_until([&] {
          return entered_future.wait_for(0ms) == std::future_status::ready;
        })) {
      std::_Exit(84);
    }
    // Keep the main thread occupied: the handler cannot finish its synchronous
    // main queue call. Aborting after detach would deadlock this child.
    release.set_value();
    if (reading_future.wait_for(5s) != std::future_status::ready) {
      std::_Exit(85);
    }
    context.value.reset();
    std::_Exit(86);
  }
  return 87;
}
} // namespace

int main(int argc, char* argv[]) {
  if (argc == 2) {
    return run_death_case(argv[1]);
  }
  using namespace boost::ut;
  using namespace boost::ut::literals;
  using namespace std::chrono_literals;

  "main thread destruction aborts before waiting for dispatcher callbacks"_test = [executable = argv[0]] {
    for (const auto* mode : {"--destroy-main-thread",
                             "--destroy-main-queue",
                             "--destroy-with-main-queue-reader"}) {
      const auto result = run_death_case(executable,
                                         mode);
      expect(result.spawned) << mode << fatal;
      expect(result.completed) << mode << fatal;
      expect(WIFSIGNALED(result.status)) << mode << fatal;
      expect(WTERMSIG(result.status) == SIGABRT) << mode;
    }
  };

  "make rejects unavailable dispatchers without main queue cleanup"_test = [] {
    test_context context;
    auto capture = std::make_shared<int>(0);
    auto weak = std::weak_ptr(capture);
    auto stopped_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto stopped = std::make_shared<pqrs::dispatcher::dispatcher>(stopped_source);
    stopped->terminate();
    auto result = monitor::make({
        .dispatcher = stopped,
        .handlers = {.input_source_changed = [capture = std::move(capture)](const auto&) {}},
    });
    expect(!result) << fatal;
    expect(result.error() == monitor::make_error::dispatcher_unavailable);
    expect(weak.expired());
    auto expired = std::weak_ptr(stopped);
    stopped.reset();
    auto missing = monitor::make({.dispatcher = expired});
    expect(!missing) << fatal;
    expect(missing.error() == monitor::make_error::dispatcher_unavailable);
    expect(native::registrations.load() == 0_i);
    expect(native::removals.load() == 0_i);
  };

  "make delivers the initial source and suppresses equal snapshots"_test = [] {
    test_context context;
    std::vector<bool> values;
    context.create({.input_source_changed = [&](const auto& source) {
      values.push_back(CFEqual(*source,
                               CFSTR("a")));
    }});
    context.flush();
    expect(values == std::vector<bool>{true});
    native::emit();
    context.flush();
    expect(values == std::vector<bool>{true});
    native::source = 2;
    native::emit();
    context.flush();
    expect(values == std::vector<bool>({true,
                                        false}));
    native::source = 1;
    native::emit();
    context.flush();
    expect(values == std::vector<bool>({true,
                                        false,
                                        true}));
    expect(native::queries.load() == 4_i);
    context.destroy();
    expect(native::registrations.load() == 1_i);
    expect(native::removals.load() == 1_i);
    expect(!native::observer);
    expect(!native::wrong_thread.load());
  };

  "unavailable sources are skipped until a valid snapshot arrives"_test = [] {
    test_context context;
    native::source = 0;
    int notifications = 0;
    context.create({.input_source_changed = [&](const auto&) {
      ++notifications;
    }});
    context.flush();
    expect(notifications == 0_i);
    native::source = 1;
    native::emit();
    context.flush();
    expect(notifications == 1_i);
    native::source = 0;
    native::emit();
    context.flush();
    native::source = 1;
    native::emit();
    context.flush();
    expect(notifications == 1_i);
    context.destroy();
  };

  "destruction waits for main queue startup and native observer removal"_test = [] {
    test_context context;
    auto capture = std::make_shared<int>(0);
    auto weak = std::weak_ptr(capture);
    context.create({.input_source_changed = [capture = std::move(capture)](const auto&) {}});
    auto destruction = std::async(std::launch::async, [&] {
      context.value.reset();
    });
    // Do not service the main queue yet: destruction cannot finish before the
    // queued registration and its matching removal have both run there.
    expect(destruction.wait_for(50ms) == std::future_status::timeout);
    expect(native::registrations.load() == 0_i);
    expect(!weak.expired());
    finish(destruction);
    expect(native::registrations.load() == 1_i);
    expect(native::removals.load() == 1_i);
    expect(weak.expired());
    expect(!native::observer);
    expect(!native::wrong_thread.load());
  };

  "destruction waits while a handler synchronously reads on the main queue"_test = [] {
    test_context context;
    std::promise<void> entered, release;
    auto entered_future = entered.get_future();
    auto release_future = release.get_future().share();
    std::atomic<bool> read_finished{false};
    auto capture = std::make_shared<int>(0);
    auto weak = std::weak_ptr(capture);
    context.create({.input_source_changed = [&, capture = std::move(capture)](const auto&) {
      native::handler_running = true;
      entered.set_value();
      if (release_future.wait_for(5s) != std::future_status::ready) {
        std::abort();
      }
      pqrs::gcd::dispatch_sync_on_main_queue(^{
        native::check_thread();
        read_finished = true;
      });
      native::handler_running = false;
    }});
    if (!pump_until([&] {
          return entered_future.wait_for(0ms) == std::future_status::ready;
        })) {
      std::abort();
    }
    auto destruction = std::async(std::launch::async, [&] {
      context.value.reset();
    });
    const auto before_release = destruction.wait_for(50ms);
    expect(!weak.expired());
    expect(native::removals.load() == 0_i);
    release.set_value();
    finish(destruction);
    expect(before_release == std::future_status::timeout);
    expect(read_finished.load());
    expect(!native::removed_during_handler.load());
    expect(native::removals.load() == 1_i);
    expect(!native::wrong_thread.load());
    expect(weak.expired());
  };

  "destruction cancels queued notifications without waiting for unrelated work"_test = [] {
    test_context context;
    int notifications = 0;
    context.create({.input_source_changed = [&](const auto&) {
      ++notifications;
    }});
    context.flush();
    expect(notifications == 1_i);
    test_client blocker(context.dispatcher);
    std::promise<void> entered, release;
    auto entered_future = entered.get_future();
    auto release_future = release.get_future().share();
    blocker.enqueue_to_dispatcher([&] {
      entered.set_value();
      release_future.wait();
    });
    if (entered_future.wait_for(5s) != std::future_status::ready) {
      std::abort();
    }
    native::source = 2;
    native::emit();
    auto destruction = std::async(std::launch::async, [&] {
      context.value.reset();
    });
    finish(destruction);
    expect(notifications == 1_i);
    expect(native::removals.load() == 1_i);
    release.set_value();
    context.flush();
    expect(notifications == 1_i);
  };

  "a handler can defer destruction onto its dispatcher"_test = [] {
    test_context context;
    std::promise<void> destroyed;
    auto destroyed_future = destroyed.get_future();
    std::atomic<bool> handler_off_main{false};
    context.create({.input_source_changed = [&](const auto&) {
      handler_off_main = pthread_main_np() == 0;
      context.value->enqueue_to_dispatcher([&] {
        context.value.reset();
        destroyed.set_value();
      });
    }});
    finish(destroyed_future);
    expect(handler_off_main.load());
    expect(!context.value);
    expect(native::registrations.load() == 1_i);
    expect(native::removals.load() == 1_i);
    expect(!native::observer);
    expect(!native::wrong_thread.load());
    context.flush();
  };

  "omitted handlers still register and remove their native observer"_test = [] {
    test_context context;
    context.create();
    context.flush();
    native::source = 2;
    native::emit();
    context.flush();
    context.destroy();
    expect(native::registrations.load() == 1_i);
    expect(native::removals.load() == 1_i);
    expect(!native::wrong_thread.load());
  };

  return 0;
}
