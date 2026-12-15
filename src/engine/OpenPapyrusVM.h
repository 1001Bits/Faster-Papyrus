// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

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

		// Core VM lifecycle & scheduling overrides
		void               Update(float a_budgetMS);
		void               PushTask(RE::BSScript::Internal::CodeTasklet* a_tasklet);
		FunctionCallStatus AttemptFunctionCall(
			RE::BSScript::Stack*                                               a_stack,
			const RE::BSTSmartPointer<RE::BSScript::Internal::IFuncCallQuery>& a_query,
			bool                                                               a_callingFromTasklets);
		bool AttemptFunctionReturn(RE::BSScript::Stack* a_stack, bool a_frameCompleted, bool a_callingFromTasklets);
		bool AllStacksFrozen() const;

		// Suspension & save-compatibility helpers
		void SuspendStack(
			const RE::BSTSmartPointer<RE::BSScript::Stack>&                    a_stack,
			const RE::BSTSmartPointer<RE::BSScript::Internal::IFuncCallQuery>& a_query,
			const SuspendedStackManager::SuspendDetails&                       a_details);
		void AttemptStackResume(RE::BSScript::Internal::SuspendedStack& a_suspendedStack, bool a_callingFromTasklets);
		void PrepareForSave();
		void OnDropAllRunningData();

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
			RE::BSScript::IFunction::CallResult&                a_resultOut);
		void          ProcessUpdateWindow(float a_updateBudgetMS, std::chrono::steady_clock::time_point a_updateStart);
		std::uint32_t ServeUpdateRequests(UpdateWindow::Request* a_list);

	private:
		void ProcessResumeQueue(float a_budgetMS, std::uint32_t& a_outSuspendedStacksCount);
		void ProcessMessageQueue(
			float                                 a_budgetMS,
			float                                 a_updateBudgetMS,
			std::chrono::steady_clock::time_point a_updateStart,
			std::uint32_t&                        a_outRunningStacksCount,
			std::uint32_t&                        a_outFunctionMsgCount);

		RE::BSScript::Internal::VirtualMachine* vm_;
		TaskletManager                          taskletManager_;
		SuspendedStackManager                   suspendedStackManager_;
		std::atomic<UpdateWindow::Request*>     updateRequests_{ UpdateWindow::Closed() };
	};
}
