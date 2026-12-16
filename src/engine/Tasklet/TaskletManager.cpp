// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#include "TaskletManager.h"

#include "Plugin.h"
#include "api/SchedulerRegistry.h"
#include "engine/Addresses.h"
#include "engine/BSScriptUtil.h"

#include <Windows.h>

namespace Engine
{
	namespace Scheduler = OpenPapyrusF4::Scheduler;

	namespace
	{
		using Clock = std::chrono::steady_clock;
		std::atomic<std::uint64_t> g_nextTaskId{ 1 };

		std::uint64_t ToNanoseconds(Clock::duration a_duration) noexcept
		{
			return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(a_duration).count());
		}

		thread_local bool g_isWorkerThread = false;
	}

	bool TaskletManager::IsWorkerThread() noexcept
	{
		return g_isWorkerThread;
	}

	TaskletManager::TaskletManager()
	{
		const auto workerCount = std::clamp(std::thread::hardware_concurrency() / 2, 1u, kMaxWorkers);
		logger::info("TaskletManager starting with {} worker threads"sv, workerCount);

		workers_.reserve(workerCount);
		for (std::uint32_t i = 0; i < workerCount; ++i) {
			workers_.emplace_back([this, i] { WorkerLoop(i); });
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

	Scheduler::Candidate TaskletManager::QueuedTask::Describe(Clock::time_point a_now) const noexcept
	{
		const auto* name = scriptName.c_str();
		return { taskId, ToNanoseconds(a_now - queuedAt), stackId, name ? name : "" };
	}

	bool TaskletManager::CanDispatch() const
	{
		if (stopDepth_ != 0 || taskQueue_.empty()) {
			return false;
		}

		const auto& head = taskQueue_.front();
		if (head.taskId == 0 || !Scheduler::GetCallbacks()->select) {
			return true;
		}

		// Wait for slices with unknown stack identity, including slices dispatched before registration.
		if (head.stackId == 0) {
			return running_ == 0;
		}
		const auto knownRunning = std::ranges::count_if(runningStacks_, [](auto a_stackId) { return a_stackId != 0; });
		return running_ == static_cast<std::size_t>(knownRunning) &&
			std::ranges::find(runningStacks_, head.stackId) == runningStacks_.end();
	}

	std::size_t TaskletManager::SelectTask(const Scheduler::CallbacksV1& a_callbacks) const
	{
		std::array<Scheduler::Candidate, Scheduler::kLookahead> candidates;
		std::size_t count = 0;
		const auto now = Clock::now();
		for (const auto& task : taskQueue_) {
			if (count == candidates.size() || !task.reorderable) {
				break;
			}
			candidates[count++] = task.Describe(now);
		}
		return Scheduler::SelectTask(a_callbacks, std::span(candidates).first(count), runningStacks_);
	}

	void TaskletManager::WorkerLoop(std::uint32_t a_workerIndex)
	{
		g_isWorkerThread = true;
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

		std::unique_lock lk(lock_);
		while (true) {
			workAvailable_.wait(lk, [&] { return quit_ || CanDispatch(); });
			if (quit_) {
				return;
			}

			const auto* callbacks = taskQueue_.front().taskId != 0 ? Scheduler::GetCallbacks() : nullptr;
			const auto index = callbacks && callbacks->select && taskQueue_.size() > 1 && taskQueue_.front().reorderable ?
			                       SelectTask(*callbacks) : 0;
			auto selected = taskQueue_.begin() + static_cast<std::ptrdiff_t>(index);
			auto queued = std::move(*selected);
			if (index == 0) {
				taskQueue_.pop_front();
			} else {
				taskQueue_.erase(selected);
			}
			runningStacks_[a_workerIndex] = queued.stackId;
			++running_;
			const auto onComplete = callbacks ? callbacks->onComplete : nullptr;
			const auto dispatch = onComplete ? queued.Describe(Clock::now()) : Scheduler::Candidate{};
			lk.unlock();
			auto tasklet = std::move(queued.tasklet);
			Clock::duration elapsed{};

			// Hold strong references to both stack and tasklet across the slice so mid-slice
			// handoffs/completions on another thread can never cause a use-after-free.
			if (tasklet) {
				RE::BSTSmartPointer<RE::BSScript::Stack> heldStack{ tasklet->stack };
				const auto start = onComplete ? Clock::now() : Clock::time_point{};
				try {
					Addresses::CodeTaskletProcess(tasklet.get());
				} catch (...) {
					logger::critical("[OpenPapyrusF4] CodeTasklet threw an unhandled exception while processing"sv);
					spdlog::default_logger()->flush();
					F4SE::stl::report_and_fail("[OpenPapyrusF4] CodeTasklet threw an unhandled exception while processing");
				}
				if (onComplete) {
					elapsed = Clock::now() - start;
				}
				heldStack.reset();
				tasklet.reset();
			}

			lk.lock();
			if (onComplete) {
				onComplete(&dispatch, ToNanoseconds(elapsed));
			}
			runningStacks_[a_workerIndex] = 0;
			--running_;
			if (const auto* registered = Scheduler::GetCallbacks(); registered && registered->select) {
				workAvailable_.notify_all();
			}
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
			QueuedTask queued{};
			queued.tasklet = a_tasklet;
			if (Scheduler::GetCallbacks()) {
				queued.taskId = g_nextTaskId.fetch_add(1, std::memory_order_relaxed);
				queued.queuedAt = Clock::now();
				if (const auto& stack = a_tasklet->stack; stack) {
					queued.stackId = stack->stackID;
					queued.reorderable = queued.stackId != 0 && stack->stackType == BSScriptUtil::kStackTypeNormal;
					auto* frame = stack->top;
					while (frame && frame->previousFrame) {
						frame = frame->previousFrame;
					}
					if (frame && frame->owningFunction) {
						queued.scriptName = frame->owningFunction->GetObjectTypeName();
					}
				}
			}
			taskQueue_.push_back(std::move(queued));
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
