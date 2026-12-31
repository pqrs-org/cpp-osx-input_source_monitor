#include <cerrno>
#include <cstring>
#include <iostream>
#include <memory>
#include <pqrs/osx/autorelease_pool.hpp>
#include <pqrs/osx/input_source_monitor.hpp>
#include <pthread.h>
#include <signal.h>
#include <thread>
#include <utility>

int main() {
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals,
            SIGINT);
  // Block SIGINT before starting any threads so they inherit the mask.
  if (const auto error = pthread_sigmask(SIG_BLOCK,
                                         &signals,
                                         nullptr);
      error != 0) {
    std::cerr << "Failed to block SIGINT: " << std::strerror(error) << std::endl;
    return 1;
  }

  // Restore the default disposition after blocking SIGINT so sigwait can
  // receive it even if the parent ignored it.
  struct sigaction action{};
  action.sa_handler = SIG_DFL;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGINT,
                &action,
                nullptr) != 0) {
    const auto error = errno;
    std::cerr << "Failed to restore the default SIGINT disposition: " << std::strerror(error) << std::endl;
    return 1;
  }

  auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
  auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(
      time_source,
      pqrs::osx::autorelease_pool::execute_with_autorelease_pool);

  auto result = pqrs::osx::input_source_monitor::make({
      .dispatcher = dispatcher,
      .handlers = {
          .input_source_changed = [](const auto& input_source_ptr) {
            std::cout << "input_source_changed: ";
            if (auto input_source_id = pqrs::osx::input_source::make_input_source_id(*input_source_ptr)) {
              std::cout << *input_source_id;
            }
            std::cout << std::endl;
          },
      },
  });
  if (!result) {
    std::cerr << pqrs::osx::input_source_monitor::make_error_message(result.error()) << std::endl;
    dispatcher->terminate();
    return 1;
  }

  int exit_status = 0;
  std::thread signal_thread([&signals, &exit_status,
                             monitor = std::move(*result)]() mutable {
    int received_signal;
    if (const auto error = sigwait(&signals,
                                   &received_signal);
        error != 0) {
      std::cerr << "Failed to wait for SIGINT: " << std::strerror(error) << std::endl;
      exit_status = 1;
    }

    // Removing the monitor's observer uses the main queue synchronously.
    // Keep the main run loop running until the monitor has been destroyed.

    monitor.reset();

    // Schedule the stop on the main run loop so an early SIGINT is also
    // handled if the main thread has yet to enter CFRunLoopRun().
    auto run_loop = CFRunLoopGetMain();
    CFRunLoopPerformBlock(run_loop,
                          kCFRunLoopDefaultMode,
                          ^{
                            CFRunLoopStop(run_loop);
                          });
    CFRunLoopWakeUp(run_loop);
  });

  CFRunLoopRun();
  signal_thread.join();
  dispatcher->terminate();

  if (exit_status == 0) {
    std::cout << "finished" << std::endl;
  }

  return exit_status;
}
