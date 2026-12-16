// SPDX-License-Identifier: GPL-3.0-or-later

#include "SchedulerRegistry.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>

namespace OpenPapyrusF4::Scheduler
{
	namespace
	{
		std::mutex g_registrationLock;
		CallbacksV1 g_storage{};
		std::atomic<const CallbacksV1*> g_callbacks{ nullptr };
	}

	std::uint32_t RegisterCallbacks(const CallbacksV1* a_callbacks) noexcept
	{
		if (!a_callbacks || (!a_callbacks->select && !a_callbacks->onComplete)) {
			return 0;
		}

		std::lock_guard lock(g_registrationLock);
		if (g_callbacks.load(std::memory_order_relaxed)) {
			return 0;
		}
		g_storage = *a_callbacks;
		g_callbacks.store(&g_storage, std::memory_order_release);
		return 1;
	}

	const CallbacksV1* GetCallbacks() noexcept
	{
		return g_callbacks.load(std::memory_order_acquire);
	}

	std::size_t SelectTask(
		const CallbacksV1& a_callbacks,
		std::span<const Candidate> a_queue,
		std::span<const std::uint32_t> a_runningStacks) noexcept
	{
		std::array<Candidate, kLookahead> candidates;
		std::array<std::size_t, kLookahead> indices;
		std::uint32_t count = 0;

		for (std::size_t i = 0; i < std::min(a_queue.size(), kLookahead); ++i) {
			const auto& task = a_queue[i];
			const auto eligible = std::span(candidates).first(count);
			if (task.stackId == 0) {
				break;
			}
			if (std::ranges::find(a_runningStacks, task.stackId) != a_runningStacks.end() ||
				std::ranges::find(eligible, task.stackId, &Candidate::stackId) != eligible.end()) {
				continue;
			}
			candidates[count] = task;
			indices[count++] = i;
		}

		if (!a_callbacks.select || count < 2) {
			return 0;
		}

		const auto chosenId = a_callbacks.select(candidates.data(), count);
		const auto eligible = std::span(candidates).first(count);
		const auto chosen = std::ranges::find(eligible, chosenId, &Candidate::taskId);
		return chosen == eligible.end() ? indices.front() : indices[chosen - eligible.begin()];
	}
}

#ifdef _WIN32
extern "C" __declspec(dllexport) std::uint32_t OpenPapyrusF4_RegisterSchedulerV1(
	const OpenPapyrusF4::Scheduler::CallbacksV1* a_callbacks) noexcept
{
	return OpenPapyrusF4::Scheduler::RegisterCallbacks(a_callbacks);
}
#endif
