#include <pqrs/thread_wait.hpp>
#include <boost/ut.hpp>
#include <pqrs/osx/input_source_monitor.hpp>

#include <atomic>
#include <chrono>
#include <memory>
#include <utility>

namespace {
class test_dispatcher_client final : public pqrs::dispatcher::dispatcher_client {
public:
  explicit test_dispatcher_client(std::weak_ptr<pqrs::dispatcher::dispatcher> dispatcher)
      : dispatcher_client(std::move(dispatcher)) {
  }

  ~test_dispatcher_client() override {
    detach_from_dispatcher();
  }
};

void wait_dispatcher(const std::shared_ptr<pqrs::dispatcher::dispatcher>& dispatcher) {
  test_dispatcher_client barrier(dispatcher);

  for (auto i = 0; i < 2; ++i) {
    auto wait = pqrs::make_thread_wait();
    barrier.enqueue_to_dispatcher( [wait] {
      wait->notify();
    });
    wait->wait_notice();
  }

}

bool pump_main_queue_until(const auto& predicate) {
  using namespace std::chrono_literals;
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  while (!predicate() && std::chrono::steady_clock::now() < deadline) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
  }
  return predicate();
}
} // namespace

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;

  "monitor"_test = [] {
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);

    auto monitor = std::make_shared<pqrs::osx::input_source_monitor>(dispatcher);

    expect(monitor != nullptr);
    expect(!monitor->connect({}).connected());

    pqrs::osx::input_source_monitor::handlers handlers{
        .input_source_changed = [](const auto&) {},
    };
    auto copied_connection = monitor->connect(handlers);
    expect(copied_connection.connected());
    expect(static_cast<bool>(handlers.input_source_changed));

    auto connection = monitor->connect(std::move(handlers));
    expect(connection.connected());
    expect(!handlers.input_source_changed);

    monitor = nullptr;
    expect(!connection.connected());
    expect(!copied_connection.connected());

    dispatcher->terminate();
    dispatcher = nullptr;
  };

  "stop invalidates pending notifications and restart delivers the initial source"_test = [] {
    using namespace std::chrono_literals;

    // A console input source may be unavailable in a headless test session.
    if (!pqrs::osx::input_source::make_current_keyboard_input_source()) {
      return;
    }

    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto monitor = std::make_unique<pqrs::osx::input_source_monitor>(dispatcher);
    std::atomic<unsigned int> notifications{0};
    auto connection = monitor->connect({
        .input_source_changed = [&](const auto&) {
          ++notifications;
        },
    });

    const auto drain_queues = [&] {
      wait_dispatcher(dispatcher);
      auto main_queue_drained = pqrs::make_thread_wait();
      dispatch_async(dispatch_get_main_queue(), ^{
        main_queue_drained->notify();
      });
      expect(pump_main_queue_until([&] {
        return main_queue_drained->wait_notice_for(0ms);
      }));
      wait_dispatcher(dispatcher);
    };

    monitor->async_start();
    monitor->async_stop();
    drain_queues();
    expect(notifications.load() == 0_u);

    monitor->async_start();
    drain_queues();
    expect(notifications.load() == 1_u);

    // A started monitor must be destructible on the main thread.
    monitor.reset();
    expect(!connection.connected());
    dispatcher->terminate();
  };

  "stop completes on the main queue after a callback reads input source properties"_test = [] {
    using namespace std::chrono_literals;

    if (!pqrs::osx::input_source::make_current_keyboard_input_source()) {
      return;
    }

    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto monitor = std::make_unique<pqrs::osx::input_source_monitor>(dispatcher);
    auto read_property = pqrs::make_thread_wait();
    std::atomic<bool> callback_entered{false};
    std::atomic<bool> callback_finished{false};
    auto connection = monitor->connect({
        .input_source_changed = [&](const auto& source) {
          callback_entered = true;
          if (read_property->wait_notice_for(3s)) {
            callback_finished = pqrs::osx::input_source::make_input_source_id(*source).has_value();
          }
        },
    });
    monitor->async_start();

    expect(pump_main_queue_until([&] {
      return callback_entered.load();
    }));
    auto completed = std::make_shared<std::atomic<bool>>(false);
    expect(monitor->async_stop([&callback_finished, completed] {
      expect(pthread_main_np() != 0);
      expect(callback_finished.load());
      *completed = true;
    }));
    expect(!completed->load());

    // The callback must be able to use the main queue while stop is pending.
    read_property->notify();
    expect(pump_main_queue_until([&] {
      return completed->load();
    }));

    // Exercise the completion even when the monitor is already stopped.
    *completed = false;
    expect(monitor->async_stop([completed] {
      *completed = true;
    }));
    expect(pump_main_queue_until([&] {
      return completed->load();
    }));

    monitor.reset();
    expect(!connection.connected());
    dispatcher->terminate();
  };

  "stop_without_start"_test = [] {
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);

    auto monitor = std::make_shared<pqrs::osx::input_source_monitor>(dispatcher);

    monitor->async_stop();
    wait_dispatcher(dispatcher);

    monitor = nullptr;

    dispatcher->terminate();
    dispatcher = nullptr;
  };

  "destroy_after_pending_stop"_test = [] {
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);

    auto monitor = std::make_shared<pqrs::osx::input_source_monitor>(dispatcher);

    monitor->async_stop();
    monitor = nullptr;

    dispatcher->terminate();
    dispatcher = nullptr;
  };

  return 0;
}
