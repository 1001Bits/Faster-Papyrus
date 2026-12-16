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

		std::uint32_t GetWorkerCount()
		{
			const auto halfCores = std::thread::hardware_concurrency() / 2;
			if (halfCores < kMaxWorkers) {
				return (std::max)(1u, halfCores);
			}
			return kMaxWorkers;
		}

		thread_local bool g_isWorkerThread = false;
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
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

		std::unique_lock lk(lock_);
		while (true) {
			workAvailable_.wait(lk, [&] { return quit_ || (stopDepth_ == 0 && !taskQueue_.empty()); });
			if (quit_) {
				return;
			}

			auto tasklet = std::move(taskQueue_.front());
			taskQueue_.pop_front();
			++running_;
			lk.unlock();

			// Hold strong references to both stack and tasklet across the slice so mid-slice
			// handoffs/completions on another thread can never cause a use-after-free.
			if (tasklet) {
				RE::BSTSmartPointer<RE::BSScript::Stack> heldStack{ tasklet->stack };
				try {
					Addresses::CodeTaskletProcess(tasklet.get());
				} catch (...) {
					logger::critical("[OpenPapyrusF4] CodeTasklet threw an unhandled exception while processing"sv);
					spdlog::default_logger()->flush();
					F4SE::stl::report_and_fail("[OpenPapyrusF4] CodeTasklet threw an unhandled exception while processing");
				}
				heldStack.reset();
				tasklet.reset();
			}

			lk.lock();
			--running_;
			if (stopWaiters_ != 0 && running_ <= 1) {
				workersIdle_.notify_all();
			}
		}
	}

	void TaskletManager::PushTask(RE::BSScript::Internal::CodeTasklet* a_tasklet)
	{
		if (!a_tasklet) {
			return;
		}
		{
			std::lock_guard lk(lock_);
			taskQueue_.emplace_back(a_tasklet);
		}
		workAvailable_.notify_one();
	}

	void TaskletManager::ClearAllTasks()
	{
		TaskletExecutionGuard guard(*this);
		{
			std::lock_guard lk(lock_);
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
		}
		workAvailable_.notify_all();
	}

	void TaskletManager::StopExecution()
	{
		constexpr auto kTimeout = std::chrono::milliseconds(4973);

		const std::size_t ownRunning = g_isWorkerThread ? 1 : 0;
		if (g_isWorkerThread) {
			logger::warn("TaskletManager::StopExecution called from a tasklet worker; not waiting for self"sv);
		}

		std::unique_lock lk(lock_);
		++stopDepth_;
		++stopWaiters_;
		const bool idled = workersIdle_.wait_for(lk, kTimeout, [&] { return running_ <= ownRunning; });
		--stopWaiters_;

		if (idled) {
			return;
		}

		const auto report = std::format(
			"[{}] A tasklet did not finish within {} ms while the VM was stopped ({} still running, stop depth {}). "
			"The VM is stuck inside a hung native function.",
			Plugin::NAME,
			std::chrono::duration_cast<std::chrono::milliseconds>(kTimeout).count(),
			running_ - ownRunning,
			stopDepth_);
		logger::critical("{}"sv, report);
		spdlog::default_logger()->flush();
		F4SE::stl::report_and_fail(report);
	}
}
