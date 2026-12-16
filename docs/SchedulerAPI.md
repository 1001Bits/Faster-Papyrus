# Scheduler Extension API

`include/OpenPapyrusF4/SchedulerAPI.h` is the C++ header for 64-bit F4SE extensions. Resolve the versioned export from `OpenPapyrusF4.dll` after F4SE loads its plugins, for example in a post-load listener.

```cpp
#include <Windows.h>
#include <OpenPapyrusF4/SchedulerAPI.h>

namespace Scheduler = OpenPapyrusF4::Scheduler;

bool RegisterScheduler(const Scheduler::CallbacksV1& callbacks)
{
    const auto module = GetModuleHandleW(L"OpenPapyrusF4.dll");
    const auto proc = module ? GetProcAddress(module, Scheduler::kRegisterExport) : nullptr;
    const auto registerV1 = reinterpret_cast<Scheduler::Register>(proc);
    return registerV1 && registerV1(&callbacks) == 1;
}
```

Registration copies the table and reserves one slot for the process lifetime. Keep the extension DLL loaded until the game exits. Either callback can be null. Register only `onComplete` to profile with FIFO dispatch. Without registration, Faster Papyrus uses FIFO and skips collecting scheduler metadata.

- `select` receives eligible candidates in FIFO order when there is a choice. Return a candidate's `taskId` to dispatch it. Returning zero or any unlisted ID dispatches the FIFO head.
- The host considers up to 128 consecutive queue entries and stops at a non-normal VM stack, an unknown stack, or an entry queued before registration. Within that window, the host offers only the earliest queued entry for each stack and excludes stacks executing on Faster Papyrus workers. With a selector registered, workers wait when the FIFO head's stack is busy or stack identities cannot be distinguished.
- `onComplete` receives the task's metadata at dispatch and the wall-clock duration of one `CodeTaskletProcess` call in nanoseconds. Entries discarded by queue clearing produce no completion callback.
- `taskId` identifies one queue entry. A stack can enqueue many slices and the VM can reuse stack IDs. `scriptName` reports the root frame's script type when available and can be shared by multiple mods.
- Callbacks run on workers under the queue lock. Keep them short, nonblocking and `noexcept`. Copy anything needed after the call. Calls into the VM or Faster Papyrus can deadlock. A hung or crashing native callback can affect the game process.

The selection filters constrain worker dispatch within a stack. Gameplay dependencies can also cross stacks, so alternative dispatch orders require in-game validation.

Run the registry tests on a host with a C++20 compiler:

```sh
g++ -std=c++20 -pthread -Iinclude -Isrc tests/SchedulerRegistryTest.cpp src/api/SchedulerRegistry.cpp -o /tmp/fp-scheduler-test
/tmp/fp-scheduler-test
```
