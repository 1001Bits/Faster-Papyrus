// SPDX-License-Identifier: GPL-3.0-or-later

#include "api/SchedulerRegistry.h"

#include <array>
#include <atomic>
#include <cassert>
#include <thread>

namespace
{
	namespace Scheduler = OpenPapyrusF4::Scheduler;

	std::uint64_t g_choice = 0;
	std::span<const Scheduler::Candidate> g_expected;
	std::size_t g_selections = 0;

	std::uint64_t Select(const Scheduler::Candidate* a_candidates, std::uint32_t a_count) noexcept
	{
		++g_selections;
		assert(a_count == g_expected.size());
		for (std::size_t i = 0; i < g_expected.size(); ++i) {
			assert(a_candidates[i].taskId == g_expected[i].taskId);
			assert(a_candidates[i].stackId == g_expected[i].stackId);
		}
		return g_choice;
	}

	void TestSelection()
	{
		const Scheduler::CallbacksV1 callbacks{ Select, nullptr };
		constexpr std::array queue{
			Scheduler::Candidate{ 1, 300, 10, "A" },
			Scheduler::Candidate{ 2, 200, 10, "A" },
			Scheduler::Candidate{ 3, 150, 30, "C" },
			Scheduler::Candidate{ 4, 100, 20, "B" },
			Scheduler::Candidate{ 5, 75, 0, "" },
			Scheduler::Candidate{ 6, 50, 40, "D" },
		};
		constexpr std::array<std::uint32_t, 1> running{ 30 };
		const std::array expected{ queue[0], queue[3] };
		g_expected = expected;
		g_choice = 4;
		assert(Scheduler::SelectTask(callbacks, queue, running) == 3);
		for (const auto fallback : { 0, 2, 3, 5, 6, 999 }) {
			g_choice = fallback;
			assert(Scheduler::SelectTask(callbacks, queue, running) == 0);
		}
		const auto selections = g_selections;
		assert(Scheduler::SelectTask(callbacks, std::span(queue).first(1), running) == 0);
		assert(g_selections == selections);

		std::array<Scheduler::Candidate, Scheduler::kLookahead + 1> longQueue{};
		for (std::uint32_t i = 0; i < longQueue.size(); ++i) {
			longQueue[i] = { i + 1, 0, i + 1, "" };
		}
		g_expected = std::span(longQueue).first(Scheduler::kLookahead);
		g_choice = longQueue.back().taskId;
		assert(Scheduler::SelectTask(callbacks, longQueue, {}) == 0);
		g_expected = {};
	}

	void TestRegistration()
	{
		assert(!Scheduler::GetCallbacks());
		assert(!Scheduler::RegisterCallbacks(nullptr));
		constexpr Scheduler::CallbacksV1 empty{};
		assert(!Scheduler::RegisterCallbacks(&empty));

		std::atomic<std::uint32_t> registered{ 0 };
		const auto onComplete = +[](const Scheduler::Candidate*, std::uint64_t) noexcept {};
		std::array<std::jthread, 8> threads;
		for (auto& thread : threads) {
			thread = std::jthread([&] {
				const Scheduler::CallbacksV1 callbacks{ nullptr, onComplete };
				registered += Scheduler::RegisterCallbacks(&callbacks);
			});
		}
		for (auto& thread : threads) {
			thread.join();
		}
		assert(registered == 1);
		const auto* callbacks = Scheduler::GetCallbacks();
		assert(callbacks && !callbacks->select && callbacks->onComplete == onComplete);
	}
}

int main()
{
	TestSelection();
	TestRegistration();
}
