[![Build Status](https://github.com/pqrs-org/cpp-osx-input_source_monitor/workflows/CI/badge.svg)](https://github.com/pqrs-org/cpp-osx-input_source_monitor/actions)
[![License](https://img.shields.io/badge/license-Boost%20Software%20License-blue.svg)](https://github.com/pqrs-org/cpp-osx-input_source_monitor/blob/main/LICENSE.md)

# cpp-osx-input_source_monitor

Call slots when Input Source is changed.

## Requirements

cpp-osx-input_source_monitor depends the following classes.

- [pqrs::dispatcher](https://github.com/pqrs-org/cpp-dispatcher)
- [pqrs::gcd](https://github.com/pqrs-org/cpp-gcd)
- [pqrs::osx::input_source](https://github.com/pqrs-org/cpp-osx-input_source)
- [pqrs::signal_slot](https://github.com/pqrs-org/cpp-signal_slot)

## Install

Copy `include/pqrs` and `vendor/vendor/include` directories into your include directory.

## Refreshing vendored dependencies

Run the following command from the repository root.

```shell
make -C vendor update
```
