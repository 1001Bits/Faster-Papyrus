// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

namespace OpenPapyrusF4::Scheduler
{
	struct Candidate
	{
		std::uint64_t taskId;     // Opaque, nonzero ID for this queue entry.
		std::uint64_t waitingNs;  // Elapsed time since insertion into the worker queue.
		std::uint32_t stackId;    // VM stack ID, or 0 if unavailable. The VM can reuse IDs.
		const char*   scriptName; // Root frame's script type at enqueue, or an empty string.
	};

	struct CallbacksV1
	{
		// Optional. Candidates are in FIFO order. Return a listed task ID, or 0 for FIFO.
		std::uint64_t (*select)(const Candidate* candidates, std::uint32_t count) noexcept;
		// Optional. Called once per dispatched slice with its dispatch metadata and wall time.
		void (*onComplete)(const Candidate* task, std::uint64_t elapsedNs) noexcept;
	};

	// Resolve from OpenPapyrusF4.dll after F4SE has loaded its plugins. Provide
	// at least one callback. Returns 1 on success, or 0 if invalid or already registered.
	// The table is copied. Keep the callback DLL loaded until process exit.
	inline constexpr char kRegisterExport[] = "OpenPapyrusF4_RegisterSchedulerV1";
	using Register = std::uint32_t (*)(const CallbacksV1* callbacks) noexcept;

	// Callbacks run under the worker-queue lock, serialized for the VM. Keep them
	// short and nonblocking. Do not call back into the game or Faster Papyrus.
	// Candidate arrays and script strings are borrowed only for each callback.
}
