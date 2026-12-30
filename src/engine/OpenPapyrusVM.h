// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "Diagnostics.h"
#include "Stack/Suspension/SuspendedStackManager.h"
#include "Tasklet/TaskletManager.h"
#include "Tasklet/TaskletUpdateWindow.h"

namespace Engine
{
	// Sidecar engine controller attached to Fallout 4's singleton BSScript::Internal::VirtualMachine.
	// Implements OpenPapyrus's decoupled tasklet workers, update window handoff, event-based stack
	// suspension, stack depth cap, native worker isolation, polling-reader pacing, and save barriers.
	class OpenPapyrusVM
	{
	public:
		enum class FunctionCallStatus : std::uint32_t
		{
			kRunning = 0,
			kComplete = 1,
			kStalled = 2
		};

		explicit OpenPapyrusVM(RE::BSScript::Internal::VirtualMachine* a_vm);
		~OpenPapyrusVM();

		OpenPapyrusVM(const OpenPapyrusVM&) = delete;
		OpenPapyrusVM(OpenPapyrusVM&&) = delete;
		OpenPapyrusVM& operator=(const OpenPapyrusVM&) = delete;
		OpenPapyrusVM& operator=(OpenPapyrusVM&&) = delete;

		static OpenPapyrusVM* Attach(RE::BSScript::Internal::VirtualMachine* a_vm);
		static OpenPapyrusVM* Get() noexcept;
		static void           Detach() noexcept;

		[[nodiscard]] RE::BSScript::Internal::VirtualMachine* GetVM() const noexcept { return vm_; }
		[[nodiscard]] TaskletManager&                         GetTaskletManager() noexcept { return taskletManager_; }
		[[nodiscard]] SuspendedStackManager&                  GetSuspendedStackManager() noexcept { return suspendedStackManager_; }
		[[nodiscard]] std::uint32_t                           GetMainThreadID() const noexcept { return mainThreadID_.load(std::memory_order_relaxed); }

		// Core VM lifecycle & scheduling overrides
		void               Update(float a_budgetMS);
		void               UpdateTasklets(float a_budgetMS);
		// Called where Fallout 4 turns queued tasklets into jobs (after physics and after rendering): adds one job
		// that keeps the tasklet phase open while workers have scripts to run.
		void               AddTaskletPhaseJob(RE::BSScript::JobList& a_jobList);
		void               PushTask(RE::BSScript::Internal::CodeTasklet* a_tasklet);
		// a_prepared: the call as a worker read and checked it, used instead of reading it again.
		FunctionCallStatus AttemptFunctionCall(
			RE::BSScript::Stack*                                               a_stack,
			const RE::BSTSmartPointer<RE::BSScript::Internal::IFuncCallQuery>& a_query,
			bool                                                               a_callingFromTasklets,
			PreparedCall*                                                      a_prepared = nullptr);
		bool AttemptFunctionReturn(RE::BSScript::Stack* a_stack, bool a_frameCompleted, bool a_callingFromTasklets);
		bool AllStacksFrozen() const;

		// Suspension & save-compatibility helpers
		void SuspendStack(
			const RE::BSTSmartPointer<RE::BSScript::Stack>&                    a_stack,
			const RE::BSTSmartPointer<RE::BSScript::Internal::IFuncCallQuery>& a_query,
			const SuspendedStackManager::SuspendDetails&                       a_details);
		void AttemptStackResume(
			RE::BSScript::Internal::SuspendedStack& a_suspendedStack,
			bool                                    a_callingFromTasklets,
			PreparedCall*                           a_prepared = nullptr);
		void PrepareForSave();
		void OnDropAllRunningData();
		void BeginLoadGameBarrier();
		void EndLoadGameBarrier();

		// Update window (worker -> Update thread hand-over for non-tasklet natives)
		[[nodiscard]] bool IsUpdateWindowOpen() const noexcept
		{
			return updateRequests_.load(std::memory_order_relaxed) != UpdateWindow::Closed();
		}
		void          OpenUpdateWindow();
		void          CloseUpdateWindow();
		bool          RunNativeOnUpdateThread(
			const RE::BSTSmartPointer<RE::BSScript::Stack>&     a_stack,
			const RE::BSTSmartPointer<RE::BSScript::IFunction>& a_function,
			std::uint64_t                                       a_objectKey,
			RE::BSScript::IFunction::CallResult&                a_resultOut,
			bool&                                               a_notRunOut);
		void          ProcessUpdateWindow(float a_updateBudgetMS, std::chrono::steady_clock::time_point a_updateStart);
		std::uint32_t ServeUpdateRequests(UpdateWindow::Request* a_list);

	private:
		// Frame pacing: Fallout 4 runs member natives that are not callable from tasklets one per frame for each script,
		// while synchronous static helpers (Utility.RandomInt, MCM.GetModSetting*, F4SE utilities) remain unthrottled in
		// the update window unless the stack queued deferred main-thread work (such as ConsoleUtil.ExecuteCommand).
		[[nodiscard]] std::uint64_t GetPacingKey(
			const RE::BSScript::Object*    a_self,
			const RE::BSScript::IFunction* a_function,
			const RE::BSScript::Stack*     a_stack) const;
		[[nodiscard]] static std::uint64_t GetStackPacingKey(const RE::BSScript::Stack* a_stack);
		[[nodiscard]] bool          IsStackConsoleFenced(
			const RE::BSScript::Stack*     a_stack,
			const RE::BSScript::IFunction* a_function);
		bool                        TryClaimUpdateTurnForCall(
			const RE::BSScript::Stack*     a_stack,
			const RE::BSScript::IFunction* a_function,
			std::uint64_t                  a_pacingKey);
		bool                        TryClaimWindowTurnForCall(
			const RE::BSScript::Stack*     a_stack,
			const RE::BSScript::IFunction* a_function,
			std::uint64_t                  a_pacingKey);
		void                        MarkStackServedThisUpdate(const RE::BSScript::Stack* a_stack);
		void                        BeginPacingUpdate();
		float                       ProcessNextUpdateStacks(float a_budgetMS);  // returns the milliseconds used

		// Tasklet phase: during play Fallout 4 runs script tasklets as jobs after Update, so natives marked callable
		// from tasklets run inline there, on game threads. The phase job runs such calls that workers parked for it and
		// carries those scripts on itself until they wait, each native holding phaseLock_ shared; the phase opens and
		// closes under it exclusively, so they never overlap the rest of the frame. Workers never run natives: game
		// code keeps per-thread state (Havok's memory router) that only game threads set up.
		[[nodiscard]] static bool CanRunInlineInTaskletPhase(const RE::BSScript::IFunction* a_function);
		[[nodiscard]] bool        HasWorkForTaskletPhase();
		static void               TaskletPhaseJob(void* a_engine);
		void                      RunTaskletPhase();
		RE::BSScript::IFunction::CallResult CallNativeSerialized(
			RE::BSScript::IFunction*                        a_function,
			const RE::BSTSmartPointer<RE::BSScript::Stack>& a_stack,
			bool                                            a_inScriptTasklet);

		// Mix the whole key before bucketing.
		struct PacingKeyHash
		{
			std::size_t operator()(std::uint64_t a_key) const noexcept
			{
				const std::uint64_t x = (a_key ^ 0xE3839EA9ull) * 0x9E3779B97F4A7C15ull;
				return static_cast<std::size_t>(x ^ (x >> 31));
			}
		};

		void ProcessResumeQueue(float a_budgetMS, float a_thawBudgetMS, std::uint32_t& a_outSuspendedStacksCount);
		// Runs calls prepared on workers, oldest first, until a_deadline (at least one); returns how many ran.
		std::size_t ProcessPreparedCalls(std::chrono::steady_clock::time_point a_deadline);
		void        ServePendingUpdateRequests();
		// Pops and runs one queued function message; false when the queue is empty. The start of a script created during
		// this Update is held for the next one instead.
		bool        RunNextFunctionMessage(RE::BSScript::Internal::FunctionMessage& a_message);
		void        RunFunctionMessage(RE::BSScript::Internal::FunctionMessage& a_message);
		void        RunDeferredStarts();
		void        RequeueDeferredStarts();  // back to the game's queue before a freeze or save
		void ProcessMessageQueue(
			float          a_budgetMS,
			std::uint32_t& a_outRunningStacksCount,
			std::uint32_t& a_outFunctionMsgCount);

		RE::BSScript::Internal::VirtualMachine* vm_;
		std::atomic<std::uint32_t>              mainThreadID_{ 0 };
		TaskletManager                          taskletManager_;
		SuspendedStackManager                   suspendedStackManager_;
		std::atomic<UpdateWindow::Request*>     updateRequests_{ UpdateWindow::Closed() };
		void ReportDiagnostics();

		bool                                    diagEnabled_{ false };
		Diagnostics                             diag_;
		std::chrono::steady_clock::time_point   diagLastReport_{};
		std::atomic<bool>                       taskletPhaseOpen_{ false };
		std::atomic<bool>                       taskletPhaseSeen_{ false };    // the game turns tasklets into jobs
		std::atomic<bool>                       loadGameBarrierActive_{ false };
		std::atomic<std::uint32_t>              phasesSinceUpdate_{ 0 };
		std::shared_mutex                       phaseLock_;  // shared: inline natives; exclusive: open, close, update thread
		std::mutex                              pacingLock_;
		std::unordered_set<std::uint64_t, PacingKeyHash> objectsUsedThisUpdate_;
		std::atomic<bool>                       hasDeferredFencedStacks_{ false };
		std::unordered_set<std::uint32_t>       deferredFenceStacksThisUpdate_;
		std::atomic<bool>                       hasConsoleFencedStacks_{ false };
		std::unordered_map<std::uint32_t, std::uint32_t> consoleFenceStacks_;
		std::uint32_t                           firstStackIDThisUpdate_{ 0 };  // stacks from this ID on started this Update
		std::mutex                              deferredLock_;
		std::vector<RE::BSScript::Internal::FunctionMessage> deferredStarts_;
	};
}
