// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace Engine::UpdateWindow
{
	// Reserve about 5% of remaining Update budget for slow natives and type unloading.
	inline constexpr double kRemainingBudgetFraction = 0.947;

	// Stop spinning after about 250 us with no new hand-over requests (covers OS worker wakeup latency).
	inline constexpr std::int64_t kMaxIdleMicroseconds = 247;

	inline constexpr std::uint32_t kMinPauses = 7;
	inline constexpr std::uint32_t kMaxPauses = 509;

	// Worker spin before falling back to atomic::wait.
	inline constexpr std::uint32_t kWorkerSpinPauses = 251;

	// Native call handed from a tasklet worker to the Update thread. Lives on the worker's stack.
	struct Request
	{
		static constexpr std::uint32_t kPending = 0;
		static constexpr std::uint32_t kDone = 1;
		static constexpr std::uint32_t kSleeping = 2;

		const RE::BSTSmartPointer<RE::BSScript::Stack>& stack;
		RE::BSScript::IFunction*                        function;
		std::uint64_t                                   objectKey{ 0 };  // non-zero: frame-paced native on this object
		RE::BSScript::IFunction::CallResult             result{};
		bool                                            notRun{ false };  // update thread did not call the native
		std::chrono::steady_clock::time_point           queuedAt{};       // set only with bDiagnostics
		Request*                                        next{ nullptr };
		std::atomic<std::uint32_t>                      state{ kPending };
	};

	inline Request* Closed() noexcept
	{
		return reinterpret_cast<Request*>(std::uintptr_t{ 1 });
	}
}
