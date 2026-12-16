// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "OpenPapyrusF4/SchedulerAPI.h"

#include <cstddef>
#include <span>

namespace OpenPapyrusF4::Scheduler
{
	inline constexpr std::size_t kLookahead = 128;

	[[nodiscard]] std::uint32_t RegisterCallbacks(const CallbacksV1* a_callbacks) noexcept;
	[[nodiscard]] const CallbacksV1* GetCallbacks() noexcept;

	// The caller supplies a reorderable prefix whose head is ready to run.
	[[nodiscard]] std::size_t SelectTask(
		const CallbacksV1& a_callbacks,
		std::span<const Candidate> a_queue,
		std::span<const std::uint32_t> a_runningStacks) noexcept;
}
