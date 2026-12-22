# VSOMEIP Common Testing Framework

This framework provides utilities for creating uniform, multi-process tests
for VSOMEIP-based applications.

The core pattern involves a **Manager** process that orchestrates child
processes and synchronizes key execution points in the test scenario.
Communication and synchronization are achieved through a shared memory segment.

## Common Organization

For a typical `FEATURE`, there is a `"$FEATURE"_tests/` folder. I.e., for FEATURE=request_debounce:

```bash
request_debounce_tests/
├── CMakeLists.txt
├── conf
│   ├── request_debounce_test_client.json.in
│   ├── request_debounce_test_service.json.in
├── request_debounce_test.md
├── request_debounce_test_client.cpp
├── request_debounce_test_common.hpp
├── request_debounce_test_service.cpp
├── request_debounce_test_manager.cpp
└── docs
    ├── request_debounce_test_client.png
    ├── request_debounce_test_client.puml
    ├── request_debounce_test_service.png
    └── request_debounce_test_service.puml

```

Of note:

- **`docs/`**: joins all artifacts related to documentation sans the markdown;
- **`conf/`**: Defines the configuration for VSOMEIP applications;
- **`"$FEATURE"_test.md`**: Explains the test logic and rationale, linking
  available documents if needed.

The rest are typical C++ artifacts using CMake as a build system. Note that the
expected entrypoint for this case is the executable generated from `request_debounce_test_manager.cpp`.

In general, the following kind of tests exist:

- Intra-ECU communication, where only the master container is relevant.
- Inter-ECU communication, where there must be a manager instance in each
  container, and a network configuration standard for both containers.

![An image that contains a diagram consisting of "Intra-ECU communication" and "Inter-ECU communication" setup in containers.](docs/network-tests-common-setup.png)

## Key Components

### shared_memory_t (common/interprocess.hpp)

Used for synchronization between the manager and child processes. The manager
(master, `shared_memory_master_t`) creates the shared memory segment and tracks
the state of all participants. Child processes (slaves, `shared_memory_slave_t`)
connect to this segment to coordinate their actions at specific points in the
test flow.

*Only one master should be created*. Many slaves *can* be created without
issues, provided the instance on the master has already been created.
Regardless of variant, a common name which designates the shared memory block
must be given.

```c++
// common.hpp
static const char* shm_name = "SHM_FOR_TEST";
enum class state_t {
    VARIANT_1,
    VARIANT_2,
    // ...
};
// Manager process, must specify number of processes, including the master.
auto shm = shared_memory_master_t<state_t>(shm_name, 3);
// Child process
auto shm = shared_memory_slave_t<state_t>(shm_name);
```

#### Usage Overview

When creating the master shared memory, you must specify the expected number
of processes (including the manager itself). This ensures that synchronization
primitives, such as barriers and channels, are correctly sized for the test scenario.

### barrier

The `barrier` is a synchronization primitive built on top of `shared_memory_t`.
It ensures that all participating processes (as specified during master
creation) reach a certain execution point before any are allowed to proceed.
This is essential for coordinating steps in multi-process tests, preventing
race conditions and ensuring deterministic test flow.

### bounded_channel

The `bounded_channel` is another primitive that leverages `shared_memory_t`
to provide a message-passing mechanism from child processes to the manager.
It allows child processes to send status updates or results, which the manager
can receive and process in a controlled, thread-safe manner. The channel is
bounded, meaning it has a fixed capacity, and is sized according to the number
of processes specified at shared memory creation.
