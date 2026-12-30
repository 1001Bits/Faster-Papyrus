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
		// Wakes workers for the tasks this thread queued inside a WakeBatch so far.
		void FlushWakes();
		// Starts a new Update: every script's next turn counts as its first of the Update again.
		void BeginUpdate();

		// While a thread collects, the tasklets it pushes go to a_sink instead of the workers, so a game job thread can
		// carry the scripts it resumes on itself. Pass nullptr to stop.
		static void CollectPushesOnThisThread(std::deque<RE::BSTSmartPointer<RE::BSScript::Internal::CodeTasklet>>* a_sink) noexcept;
		// Runs one tasklet on the calling (game) thread, counted as running so a stop waits for it; false, and nothing
		// run, while execution is stopped.
		bool RunTaskletHere(const RE::BSTSmartPointer<RE::BSScript::Internal::CodeTasklet>& a_tasklet);
		// Tracks an external game-thread execution phase (such as RunTaskletPhase) so StopExecution waits for it to
		// finish before save, load, reload, or drop barriers proceed.
		bool TryBeginExternalExecution();
		void EndExternalExecution();
		[[nodiscard]] bool IsStopping() const noexcept { return stopRequested_.load(std::memory_order_acquire); }
		void ClearAllTasks();
		void StartExecution();
		void StopExecution();

		[[nodiscard]] static bool IsWorkerThread() noexcept;
		[[nodiscard]] std::size_t GetQueueLength();
		// True while tasklets are queued or running on workers / RunTaskletHere.
		[[nodiscard]] bool HasWork();
		// True while any worker thread or external tasklet phase is actively executing.
		[[nodiscard]] bool IsExecuting();

	private:
		void WorkerLoop();
		[[noreturn]] static void ReportTaskletException(const RE::BSScript::Stack* a_stack, const char* a_what);

		std::mutex                                              lock_;
		std::condition_variable                                 workAvailable_;
		std::condition_variable                                 workersIdle_;
		std::deque<RE::BSTSmartPointer<RE::BSScript::Internal::CodeTasklet>> firstTurnQueue_;  // no turn yet this Update
		std::deque<RE::BSTSmartPointer<RE::BSScript::Internal::CodeTasklet>> taskQueue_;       // already had a turn
		std::unordered_set<std::uint32_t>                       ranThisUpdate_;  // stack IDs a worker took this Update
		std::uint32_t                                           firstTurnStreak_{ 0 };
		std::size_t                                             running_{ 0 };
		std::size_t                                             externalPhases_{ 0 };
		std::size_t                                             stopWaiters_{ 0 };
		std::uint32_t                                           stopDepth_{ 0 };
		bool                                                    quit_{ false };
		std::atomic<bool>                                       stopRequested_{ false };
		std::vector<std::thread>                                workers_;
	};

	// Tasks the holding thread queues wait for FlushWakes or the end of the batch to wake a worker, so a run of calls on
	// the update thread wakes sleeping workers once per batch instead of once per call. Batches may nest.
	class WakeBatch final
	{
	public:
		WakeBatch() = delete;
		explicit WakeBatch(TaskletManager& a_manager);
		~WakeBatch();

		WakeBatch(const WakeBatch&) = delete;
		WakeBatch(WakeBatch&&) = delete;
		WakeBatch& operator=(const WakeBatch&) = delete;
		WakeBatch& operator=(WakeBatch&&) = delete;

	private:
		TaskletManager& manager_;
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
