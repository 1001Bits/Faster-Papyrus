// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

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
		void WorkerLoop();

		std::mutex                                              lock_;
		std::condition_variable                                 workAvailable_;
		std::condition_variable                                 workersIdle_;
		std::deque<RE::BSTSmartPointer<RE::BSScript::Internal::CodeTasklet>> taskQueue_;
		std::size_t                                             running_{ 0 };
		std::size_t                                             stopWaiters_{ 0 };
		std::uint32_t                                           stopDepth_{ 0 };
		bool                                                    quit_{ false };
		std::vector<std::thread>                                workers_;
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
