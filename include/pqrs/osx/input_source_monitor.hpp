#pragma once

// pqrs::osx::input_source_monitor v3.0.0

// (C) Copyright Takayama Fumihiko 2019.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::osx::input_source_monitor` can be used safely in a multi-threaded environment.

// Destroy a successfully created monitor on a thread other than the main
// thread while the main run loop and dispatcher are still running. Destruction
// waits for dispatcher callbacks, which may synchronously use the main queue,
// then removes the native observer synchronously on the main queue. Destroying
// a successfully created monitor on the main thread aborts before waiting.

#include <cstdlib>
#include <dispatch/dispatch.h>
#include <expected>
#include <functional>
#include <memory>
#include <pqrs/dispatcher.hpp>
#include <pqrs/osx/input_source.hpp>
#include <pthread.h>
#include <utility>

namespace pqrs::osx {
class input_source_monitor final : public dispatcher::dispatcher_client {
private:
  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

public:
  enum class make_error {
    dispatcher_unavailable,
  };

  [[nodiscard]] static const char* make_error_message(make_error error) noexcept {
    switch (error) {
      case make_error::dispatcher_unavailable:
        return "dispatcher is unavailable";
    }
    return "unknown make error";
  }

  struct handlers final {
    std::function<void(cf::cf_ptr<TISInputSourceRef> input_source)> input_source_changed;
  };

  struct make_parameters final {
    // Keep this dispatcher running until monitor destruction finishes.
    std::weak_ptr<pqrs::dispatcher::dispatcher> dispatcher;
    input_source_monitor::handlers handlers{};
  };

  // Install one handler group and automatically queue registration on the main
  // queue. Deliver the initial source when available, then only source changes.
  // Every notification carries a non-null input source; unavailable reads are skipped.
  // Native reads run on the main thread; handlers run on the dispatcher and may
  // arrive before make returns. Create and assign on the dispatcher if a handler
  // accesses its owner. Omitted handlers are ignored. Handlers must not throw
  // or destroy the monitor directly; defer destruction until they return.
  // Return an error for an unavailable dispatcher. Allocation failures may throw.
  [[nodiscard]] static std::expected<std::unique_ptr<input_source_monitor>, make_error> make(make_parameters parameters) {
    auto dispatcher = parameters.dispatcher.lock();
    if (!dispatcher) {
      return std::unexpected(make_error::dispatcher_unavailable);
    }
    auto result = std::unique_ptr<input_source_monitor>(new input_source_monitor(dispatcher,
                                                                                 std::move(parameters.handlers)));
    if (!result->attached()) {
      return std::unexpected(make_error::dispatcher_unavailable);
    }
    auto state = result.get();
    result->startup_enqueued_ = true;
    dispatch_async(dispatch_get_main_queue(),
                   ^{
                     state->start_observing();
                   });
    return result;
  }

  input_source_monitor(const input_source_monitor&) = delete;

  // Destroy off the main thread, keeping its run loop running throughout.
  // Cancel queued notifications and wait for an executing handler, then remove
  // the native observer before releasing callbacks or returning to the caller.
  ~input_source_monitor() override {
    // Check before detach: an executing handler may be waiting synchronously
    // on the main queue. Waiting for it here would deadlock; native removal
    // would also dispatch_sync to the main queue itself. Factory failures have
    // not queued startup and may safely release their partial object here.
    if (startup_enqueued_ && pthread_main_np() != 0) {
      std::abort();
    }
    detach_from_dispatcher();
    if (startup_enqueued_) {
      // The serial main queue completes the previously submitted start first.
      // The monitor stays alive until that block and removal have completed.
      dispatch_sync(dispatch_get_main_queue(),
                    ^{
                      stop_observing();
                    });
    }
  }

private:
  using input_source_ptr = cf::cf_ptr<TISInputSourceRef>;

  input_source_monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                       handlers callbacks)
      : dispatcher_client(std::move(weak_dispatcher)),
        callbacks_(std::move(callbacks)) {
    dispatcher_client_constructor_exception_guard_.initialize();
  }

  // Registration, source reads and removal all run on the main thread.
  void start_observing() {
    CFNotificationCenterAddObserver(CFNotificationCenterGetDistributedCenter(),
                                    this,
                                    native_callback,
                                    kTISNotifySelectedKeyboardInputSourceChanged,
                                    nullptr,
                                    CFNotificationSuspensionBehaviorDeliverImmediately);
    update_input_source();
  }

  void stop_observing() {
    CFNotificationCenterRemoveObserver(CFNotificationCenterGetDistributedCenter(),
                                       this,
                                       kTISNotifySelectedKeyboardInputSourceChanged,
                                       nullptr);
  }

  static void native_callback(CFNotificationCenterRef,
                              void* observer,
                              CFStringRef,
                              const void*,
                              CFDictionaryRef) {
    static_cast<input_source_monitor*>(observer)->update_input_source();
  }

  void update_input_source() {
    if (auto input_source = osx::input_source::make_current_keyboard_input_source()) {
      // Destruction detaches before removing the observer, so callbacks
      // still in flight can safely submit work that is then rejected.
      enqueue_to_dispatcher([this, input_source = std::move(input_source)] {
        if (!cf::equal(last_input_source_,
                       input_source)) {
          last_input_source_ = input_source;
          if (const auto& callback = callbacks_.input_source_changed) {
            callback(input_source);
          }
        }
      });
    }
  }

  const handlers callbacks_;
  input_source_ptr last_input_source_;
  bool startup_enqueued_{false};
};
} // namespace pqrs::osx
