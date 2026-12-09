# numkit/ide_worker

[![License: 0BSD](https://img.shields.io/badge/License-0BSD-blue.svg)](LICENSE)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-blue.svg)](https://en.wikipedia.org/wiki/C%2B%2B20)

Headless IDE backend worker session and figure service for **[NumKit](https://github.com/numkit/numkit)**, bridging `StandardEngine`, `DebugSession`, and `numkit_graphics` over [`keel::ipc`](https://github.com/keelcpp/ipc).

---

## SAST Tools

[![PVS-Studio](https://img.shields.io/badge/PVS--Studio-SAST%20Verified-01a8e5?style=for-the-badge)](https://pvs-studio.com/pvs-studio/?utm_source=website&utm_medium=github&utm_campaign=open_source)

[PVS-Studio](https://pvs-studio.com/pvs-studio/?utm_source=website&utm_medium=github&utm_campaign=open_source) - static code analyzer for Enterprise (C, C++, C#, Go, and Java) and Web (JS and TS) development.

---

## Features

- **IPC Session Management (`include/numkit/ide/ide_session.hpp`)**: `IdeSession` provides synchronous frame dispatch (`processFrame`) and a two-thread blocking loop (`runBlocking`) over `keel::ipc::IpcChannel`, handling `PingReq`, `CancelReq` (interrupting running evaluations via `engine().requestCancel()`), and `ShutdownReq` immediately on the reader thread.
- **Evaluation & Interactive Debugging**: Executes `EvalReq` requests, pushes workspace snapshots, and handles `DebugSession` start, step, and stack-frame selection transitions.
- **Figure Service**: Monitors `GraphicsScene` generation updates and broadcasts figure lists and rendered figure payloads to connected IDE clients.

---

## Building & Testing

CMake target: `numkit_ide_worker` (alias `numkit::ide_worker`), test binary: `numkit_ide_worker_test` (`tests/ide_session_test.cpp`).

```bash
cmake -B build -S . -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

---

## License

This software is released under the **[BSD Zero Clause License (0BSD)](LICENSE)**.
