# MIDAS Receiver

[![C++17](https://img.shields.io/badge/C++-17-blue.svg)]()
[![License](https://img.shields.io/badge/license-MIT-green)]()


## Description

This project provides a C++ library and test applications for receiving and processing events from a MIDAS experiment. The receiver connects to the experiment server, requests events, and processes them based on predefined configurations.

## Event consumption

Consumers that must process every event should use `takeEvents(maximumCount)`.
It removes the oldest queued events and hands each event to exactly one caller.
The older `getLatestEvents()` methods remain available as non-consuming snapshot
queries, but selecting the latest N events is not appropriate for a lossless
pipeline.

Each `TimedEvent` contains wall-clock, steady-clock callback, and dequeue
timestamps. `statistics()` reports received, consumed and overflow-dropped event
counts, bytes, queue depth/high-watermark, and accumulated queue residence time.
`setEventAvailableCallback()` provides an edge-triggered wakeup when the event
queue changes from empty to non-empty, avoiding a polling thread. Event bytes
are copied once from MIDAS's transient callback buffer into `TMEvent` storage;
the event and its metadata share one ownership allocation.
The MIDAS read cache is configurable with `MidasReceiverConfig::readCacheSizeBytes`;
set it to zero when minimum callback latency matters more than batched reads.

## Project Structure

- **bin/**: Contains compiled binaries and test executables.
- **build/**: The build directory where CMake generates build files.
- **include/**: Header files for the receiver library.
- **lib/**: Compiled static library (`libmidas_receiver_lib.a`).
- **scripts/**: Build and environment setup scripts.
- **source/**: The source code for the receiver and test applications.
- **CMakeLists.txt**: The main CMake build configuration file.

## Dependencies

- **CMake**: For building the project.
- **MIDAS**: The backend system that handles event processing.
- **C++14 or higher**: For compiling the code.

## Building the Project

### Option 1: Build with Script

To build the project automatically, run the following commands:

```bash
./scripts/build.sh
```

### Option 2: Build with CMake

To build the project manually, run the following commands:

```bash
# Setup environment
cd /scripts/environment
./detect_environment.sh
source ./setup_environment.sh
cd ../..

# Create and navigate to a build directory
mkdir build && cd build

# Run CMake to configure the project
cmake ..

# Build the project
make
```

This will generate the necessary binaries in the `bin/` directory.

## Sample Receiver

Once the project is built, you can run an example midas consumer/receiver using the compiled binaries. The receiver will attempt to connect to the specified experiment server and start processing events. It operates on its own thread and does not use the generated library methods.

```bash
# Running the test binary
./build/receiever_lib_test
```

or just use

```bash
./scripts/run.sh
```

## License

This project is licensed under the MIT License - see the [LICENSE](LICENSE) file for details.

Transition registrations may optionally provide an owner callback:
`{TR_START, 100, my_begin_run_callback}`. The callback has the standard MIDAS
`INT(INT run_number, char* error)` signature and runs on the receiver's MIDAS
thread. Omitting it preserves the existing transition-buffer callback. This lets
consumers place ordered run boundaries alongside their own event processing.
