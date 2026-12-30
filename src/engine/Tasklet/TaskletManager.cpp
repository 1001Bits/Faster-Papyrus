// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#include "TaskletManager.h"

#include "Plugin.h"
#include "engine/Addresses.h"

#include <Windows.h>

namespace Engine
{
	namespace
	{
		constexpr std::uint32_t kMaxWorkers = 6;
		// Scripts on their first turn of the Update taken in a row before one that already had a turn.
		constexpr std::uint32_t kFirstTurnStreak = 3;

		std::uint32_t GetWorkerCount()
		{
			const auto halfCores = std::thread::hardware_concurrency() / 2;
			if (halfCores < kMaxWorkers) {
				return (std::max)(1u, halfCores);
			}
			return kMaxWorkers;
		}

		thread_local bool g_isWorkerThread = false;

		// Open WakeBatch scopes on this thread, and tasks it queued since its last wake.
		thread_local std::uint32_t t_wakeBatchDepth = 0;
		thread_local std::uint32_t t_pendingWakes = 0;

		// Where this thread's pushes go instead of the worker queue, while a game job thread runs scripts itself.
		thread_local std::deque<RE::BSTSmartPointer<RE::BSScript::Internal::CodeTasklet>>* t_pushSink = nullptr;
	}

	WakeBatch::WakeBatch(TaskletManager& a_manager) :
		manager_(a_manager)
	{
		++t_wakeBatchDepth;
	}

	WakeBatch::~WakeBatch()
	{
		if (--t_wakeBatchDepth == 0) {
			manager_.FlushWakes();
		}
	}

	namespace
	{
		// "Script.Function" of the frame the stack was running, or a placeholder when it cannot be read.
		std::string DescribeRunningFunction(const RE::BSScript::Stack* a_stack) noexcept
		{
			try {
				const auto* frame = a_stack ? a_stack->top : nullptr;
				const auto* function = frame ? frame->owningFunction.get() : nullptr;
				if (!function) {
					return "<no running function>";
				}
				const char* type = function->GetObjectTypeName().c_str();
				const char* name = function->GetName().c_str();
				return std::format("{}.{}", type ? type : "<unknown>", name ? name : "<unknown>");
			} catch (...) {
				return "<unreadable stack>";
			}
		}
	}

	void TaskletManager::ReportTaskletException(const RE::BSScript::Stack* a_stack, const char* a_what)
	{
		// The script's stack is left half run, so the game cannot safely go on: name what was running, as most of these
		// come from a native function of another plugin, then stop.
		const auto report = std::format(
			"[{}] A script running on a Faster Papyrus worker raised a C++ exception and the game has to stop.\n"
			"Exception: {}\nScript function: {} (stack {})\n"
			"The exception usually comes from a native function another F4SE plugin adds; please include this text "
			"and OpenPapyrusF4.log in a bug report.",
			Plugin::NAME, a_what ? a_what : "<none>", DescribeRunningFunction(a_stack), a_stack ? a_stack->stackID : 0);
		logger::critical("{}"sv, report);
		spdlog::default_logger()->flush();
		F4SE::stl::report_and_fail(report);
	}

	bool TaskletManager::IsWorkerThread() noexcept
	{
		return g_isWorkerThread;
	}

	TaskletManager::TaskletManager()
	{
		const auto workerCount = GetWorkerCount();
		logger::info("TaskletManager starting with {} worker threads"sv, workerCount);

		workers_.reserve(workerCount);
		for (std::uint32_t i = 0; i < workerCount; ++i) {
			workers_.emplace_back([this] { WorkerLoop(); });
		}
	}

	TaskletManager::~TaskletManager()
	{
		logger::info("TaskletManager stopping {} worker threads"sv, workers_.size());

		{
			std::lock_guard lk(lock_);
			quit_ = true;
			stopRequested_.store(true, std::memory_order_release);
		}
		workAvailable_.notify_all();

		for (auto& worker : workers_) {
			if (worker.joinable()) {
				worker.join();
			}
		}
	}

	void TaskletManager::WorkerLoop()
	{
		g_isWorkerThread = true;
		// Normal priority, as the game's own job threads that run tasklets in vanilla: a worker inside an inline native
		// holds up the end of the tasklet phase, so it must not wait behind other threads for the processor.
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);

		std::unique_lock lk(lock_);
		while (true) {
			workAvailable_.wait(lk, [&] {
				return quit_ || (stopDepth_ == 0 && (!firstTurnQueue_.empty() || !taskQueue_.empty()));
			});
			if (quit_) {
				return;
			}

			// Each script's first turn of an Update goes first, as vanilla runs every waiting tasklet once a frame, so
			// a script that loops through many calls cannot keep the others waiting; it still gets every few turns.
			const bool takeFirst = !firstTurnQueue_.empty() && (taskQueue_.empty() || firstTurnStreak_ < kFirstTurnStreak);
			auto&      queue = takeFirst ? firstTurnQueue_ : taskQueue_;
			firstTurnStreak_ = takeFirst ? firstTurnStreak_ + 1 : 0;
			auto tasklet = std::move(queue.front());
			queue.pop_front();
			if (tasklet && tasklet->stack) {
				ranThisUpdate_.insert(tasklet->stack->stackID);
			}
			++running_;
			lk.unlock();

			// Hold strong references to both stack and tasklet across the slice so mid-slice
			// handoffs/completions on another thread can never cause a use-after-free.
			if (tasklet) {
				RE::BSTSmartPointer<RE::BSScript::Stack> heldStack{ tasklet->stack };
				try {
					Addresses::CodeTaskletProcess(tasklet.get());
				} catch (const std::exception& e) {
					ReportTaskletException(heldStack.get(), e.what());
				} catch (...) {
					ReportTaskletException(heldStack.get(), "unknown exception type");
				}
				heldStack.reset();
				tasklet.reset();
			}

			lk.lock();
			--running_;
			if (stopWaiters_ != 0 && running_ <= 1 && externalPhases_ == 0) {
				workersIdle_.notify_all();
			}
		}
	}

	void TaskletManager::PushTask(RE::BSScript::Internal::CodeTasklet* a_tasklet)
	{
		if (!a_tasklet) {
			return;
		}
		if (t_pushSink) {
			t_pushSink->emplace_back(a_tasklet);
			return;
		}
		{
			std::lock_guard lk(lock_);
			const bool hadTurn = a_tasklet->stack && ranThisUpdate_.contains(a_tasklet->stack->stackID);
			(hadTurn ? taskQueue_ : firstTurnQueue_).emplace_back(a_tasklet);
		}
		if (t_wakeBatchDepth != 0) {
			++t_pendingWakes;
			return;
		}
		workAvailable_.notify_one();
	}

	void TaskletManager::CollectPushesOnThisThread(
		std::deque<RE::BSTSmartPointer<RE::BSScript::Internal::CodeTasklet>>* a_sink) noexcept
	{
		t_pushSink = a_sink;
	}

	bool TaskletManager::RunTaskletHere(const RE::BSTSmartPointer<RE::BSScript::Internal::CodeTasklet>& a_tasklet)
	{
		if (!a_tasklet) {
			return true;
		}
		{
			std::lock_guard lk(lock_);
			if (stopDepth_ != 0 || quit_) {
				return false;
			}
			++running_;
		}
		RE::BSTSmartPointer<RE::BSScript::Stack> heldStack{ a_tasklet->stack };
		try {
			Addresses::CodeTaskletProcess(a_tasklet.get());
		} catch (const std::exception& e) {
			ReportTaskletException(heldStack.get(), e.what());
		} catch (...) {
			ReportTaskletException(heldStack.get(), "unknown exception type");
		}
		heldStack.reset();
		{
			std::lock_guard lk(lock_);
			--running_;
			if (stopWaiters_ != 0 && running_ <= 1 && externalPhases_ == 0) {
				workersIdle_.notify_all();
			}
		}
		return true;
	}

	bool TaskletManager::TryBeginExternalExecution()
	{
		std::lock_guard lk(lock_);
		if (stopDepth_ != 0 || quit_) {
			return false;
		}
		++externalPhases_;
		return true;
	}

	void TaskletManager::EndExternalExecution()
	{
		std::lock_guard lk(lock_);
		--externalPhases_;
		if (stopWaiters_ != 0 && running_ <= 1 && externalPhases_ == 0) {
			workersIdle_.notify_all();
		}
	}

	void TaskletManager::BeginUpdate()
	{
		std::lock_guard lk(lock_);
		ranThisUpdate_.clear();
	}

	void TaskletManager::FlushWakes()
	{
		const auto pending = t_pendingWakes;
		if (pending == 0) {
			return;
		}
		t_pendingWakes = 0;
		if (pending == 1) {
			workAvailable_.notify_one();
		} else {
			workAvailable_.notify_all();
		}
	}

	std::size_t TaskletManager::GetQueueLength()
	{
		std::lock_guard lk(lock_);
		return firstTurnQueue_.size() + taskQueue_.size();
	}

	bool TaskletManager::HasWork()
	{
		std::lock_guard lk(lock_);
		return running_ != 0 || !firstTurnQueue_.empty() || !taskQueue_.empty();
	}

	bool TaskletManager::IsExecuting()
	{
		std::lock_guard lk(lock_);
		return running_ != 0 || externalPhases_ != 0;
	}

	void TaskletManager::ClearAllTasks()
	{
		TaskletExecutionGuard guard(*this);
		{
			std::lock_guard lk(lock_);
			firstTurnQueue_.clear();
			taskQueue_.clear();
		}
	}

	void TaskletManager::StartExecution()
	{
		{
			std::lock_guard lk(lock_);
			if (stopDepth_ != 0) {
				--stopDepth_;
			}
			if (stopDepth_ != 0) {
				return;
			}
			if (!quit_) {
				stopRequested_.store(false, std::memory_order_release);
			}
		}
		workAvailable_.notify_all();
	}

	void TaskletManager::StopExecution()
	{
		// A busy or slow PC can keep a script on a worker for a few seconds; only a call that never returns stops the
		// game, after a warning in the log at the first mark.
		constexpr auto kTimeout = std::chrono::milliseconds(4973);
		constexpr auto kGiveUp = std::chrono::seconds(60);

		const std::size_t ownRunning = g_isWorkerThread ? 1 : 0;
		if (g_isWorkerThread) {
			logger::warn("TaskletManager::StopExecution called from a tasklet worker; not waiting for self"sv);
		}

		std::unique_lock lk(lock_);
		++stopDepth_;
		stopRequested_.store(true, std::memory_order_release);
		++stopWaiters_;
		bool idled = workersIdle_.wait_for(lk, kTimeout, [&] { return running_ <= ownRunning && externalPhases_ == 0; });
		if (!idled) {
			logger::warn("Waiting for {} script(s) on worker threads to finish before the VM stops; still running after {} ms"sv,
				(running_ - ownRunning) + externalPhases_, std::chrono::duration_cast<std::chrono::milliseconds>(kTimeout).count());
			spdlog::default_logger()->flush();
			idled = workersIdle_.wait_for(lk, kGiveUp - kTimeout, [&] { return running_ <= ownRunning && externalPhases_ == 0; });
			if (idled) {
				logger::info("Worker threads finished; the VM stops now"sv);
			}
		}
		--stopWaiters_;

		if (idled) {
			return;
		}

		const auto report = std::format(
			"[{}] A script did not finish within {} seconds while the game was saving, loading or stopping scripts "
			"({} still running, stop depth {}). A native function it called seems to be stuck.",
			Plugin::NAME,
			std::chrono::duration_cast<std::chrono::seconds>(kGiveUp).count(),
			(running_ - ownRunning) + externalPhases_,
			stopDepth_);
		logger::critical("{}"sv, report);
		spdlog::default_logger()->flush();
		F4SE::stl::report_and_fail(report);
	}
}
