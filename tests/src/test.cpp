#include <boost/ut.hpp>
#include <pqrs/osx/input_source_monitor.hpp>

#include <memory>
#include <utility>

namespace {
void wait_dispatcher(const std::shared_ptr<pqrs::dispatcher::dispatcher>& dispatcher) {
  auto object_id = pqrs::dispatcher::make_new_object_id();
  dispatcher->attach(object_id);

  for (auto i = 0; i < 2; ++i) {
    auto wait = pqrs::make_thread_wait();
    dispatcher->enqueue(object_id, [wait] {
      wait->notify();
    });
    wait->wait_notice();
  }

  dispatcher->detach(object_id);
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
