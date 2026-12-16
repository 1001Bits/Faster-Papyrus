// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "OpenPapyrusF4/SchedulerAPI.h"

#include <array>

namespace Engine
{
	// Decoupled worker thread pool executing Papyrus CodeTasklets independently of frame rate.
	class TaskletManager
	{
	public:
		TaskletManager();
		~TaskletManager();

		TaskletManager(const TaskletManager&) = delete;
		TaskletManager(TaskletManager&&) = delete;
		TaskletManager& operator=(const TaskletManager&) = delete;
		TaskletManager& operator=(TaskletManager&&) = delete;

		void PushTask(RE::BSScript::Internal::CodeTasklet* a_tasklet);
		void ClearAllTasks();
		void StartExecution();
		void StopExecution();

		[[nodiscard]] static bool IsWorkerThread() noexcept;

	private:
		static constexpr std::uint32_t kMaxWorkers = 6;

		struct QueuedTask
		{
			RE::BSTSmartPointer<RE::BSScript::Internal::CodeTasklet> tasklet;
			std::uint64_t taskId{ 0 };
			std::uint32_t stackId{ 0 };
			std::chrono::steady_clock::time_point queuedAt{};
			RE::BSFixedString scriptName;
			bool reorderable{ false };

			[[nodiscard]] OpenPapyrusF4::Scheduler::Candidate Describe(std::chrono::steady_clock::time_point a_now) const noexcept;
		};

		void WorkerLoop(std::uint32_t a_workerIndex);
		[[nodiscard]] bool CanDispatch() const;
		[[nodiscard]] std::size_t SelectTask(const OpenPapyrusF4::Scheduler::CallbacksV1& a_callbacks) const;

		std::mutex lock_;
		std::condition_variable workAvailable_;
		std::condition_variable workersIdle_;
		std::deque<QueuedTask> taskQueue_;
		std::array<std::uint32_t, kMaxWorkers> runningStacks_{};
		std::size_t running_{ 0 };
		std::size_t stopWaiters_{ 0 };
		std::uint32_t stopDepth_{ 0 };
		bool quit_{ false };
		std::vector<std::thread> workers_;
	};

	class TaskletExecutionGuard final
	{
	public:
		TaskletExecutionGuard() = delete;
		explicit TaskletExecutionGuard(TaskletManager& a_manager) : manager_(a_manager)
		{
			manager_.StopExecution();
		}

		~TaskletExecutionGuard()
		{
			manager_.StartExecution();
		}

		TaskletExecutionGuard(const TaskletExecutionGuard&) = delete;
		TaskletExecutionGuard(TaskletExecutionGuard&&) = delete;
		TaskletExecutionGuard& operator=(const TaskletExecutionGuard&) = delete;
		TaskletExecutionGuard& operator=(TaskletExecutionGuard&&) = delete;

	private:
		TaskletManager& manager_;
	};
}
