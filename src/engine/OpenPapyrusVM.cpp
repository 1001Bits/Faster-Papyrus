// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#include "OpenPapyrusVM.h"

#include "Addresses.h"
#include "Config.h"
#include "BSScriptUtil.h"
#include "VMLayout.h"
#include "Stack/Memory/SlabMemoryPagePolicy.h"

#include <immintrin.h>

namespace Engine
{
	using namespace RE;
	using namespace RE::BSScript;
	using namespace RE::BSScript::Internal;

	namespace
	{
		std::atomic<OpenPapyrusVM*> g_instance{ nullptr };

		inline constexpr auto kAllocSuccess = static_cast<IMemoryPagePolicy::AllocationStatus>(0);
		inline constexpr auto kAllocFailed = static_cast<IMemoryPagePolicy::AllocationStatus>(1);
		inline constexpr auto kAllocOutOfMemory = static_cast<IMemoryPagePolicy::AllocationStatus>(2);

		void SetVariableObjectTyped(Variable& a_var, const BSTSmartPointer<Object>& a_obj, ObjectTypeInfo* a_typeInfo)
		{
			a_var = a_obj;
			if (a_typeInfo) {
				TypeInfo typed{ static_cast<IComplexType*>(a_typeInfo) };
				std::memcpy(&a_var, &typed, sizeof(TypeInfo));
			}
		}

		// Depth of inline native calls on this worker; a call nested in one never hands over to the update thread,
		// which may be waiting for the phase lock this worker holds, and does not take the lock again.
		thread_local std::uint32_t t_inlineNativeDepth = 0;
		// Depth of update-thread native calls holding the phase lock exclusively on this thread.
		thread_local std::uint32_t t_exclusiveNativeDepth = 0;

		std::uint32_t EstimateVanillaQueueCount(const BSTCommonStaticMessageQueue_SuspendedStack_128* a_queue) noexcept
		{
			return VMLayout::StaticQueueCount(a_queue);
		}
	}

	OpenPapyrusVM::OpenPapyrusVM(VirtualMachine* a_vm) :
		vm_(a_vm),
		mainThreadID_(GetCurrentThreadId()),
		taskletManager_(),
		suspendedStackManager_(this),
		diagEnabled_(Config::Get().diagnostics),
		diagLastReport_(std::chrono::steady_clock::now())
	{
		logger::info("OpenPapyrusVM attached to VirtualMachine @ 0x{:X}"sv, reinterpret_cast<std::uintptr_t>(a_vm));
		if (diagEnabled_) {
			logger::info("Diagnostics on: a timing summary is written every 2 seconds"sv);
		}
	}

	OpenPapyrusVM::~OpenPapyrusVM()
	{
		CloseUpdateWindow();
		EndLoadGameBarrier();
		deferredStarts_.clear();
		taskletManager_.ClearAllTasks();
		suspendedStackManager_.ExtractAllSuspendedStacks();
		logger::info("OpenPapyrusVM detached"sv);
	}

	OpenPapyrusVM* OpenPapyrusVM::Attach(VirtualMachine* a_vm)
	{
		auto* prev = g_instance.exchange(nullptr, std::memory_order_acq_rel);
		delete prev;

		auto* created = new OpenPapyrusVM(a_vm);
		g_instance.store(created, std::memory_order_release);
		return created;
	}

	OpenPapyrusVM* OpenPapyrusVM::Get() noexcept
	{
		return g_instance.load(std::memory_order_acquire);
	}

	void OpenPapyrusVM::Detach() noexcept
	{
		auto* prev = g_instance.exchange(nullptr, std::memory_order_acq_rel);
		delete prev;
	}

	void OpenPapyrusVM::PushTask(CodeTasklet* a_tasklet)
	{
		taskletManager_.PushTask(a_tasklet);
	}

	void OpenPapyrusVM::Update(float a_budgetMS)
	{
		mainThreadID_.store(GetCurrentThreadId(), std::memory_order_relaxed);
		EndLoadGameBarrier();

		// GameVM::Update never hands the VM less than 0.1 ms, and GameVM::PostLoadUpdate can legitimately hand up to
		// fPostLoadUpdateTimeMS (commonly 1000-5000 ms on heavy load orders); keep sane bounds so every phase makes
		// progress without hanging on an unset/NaN register.
		constexpr float kMinBudgetMS = 0.1f;
		constexpr float kMaxBudgetMS = 10000.0f;
		a_budgetMS = a_budgetMS >= kMinBudgetMS ? (std::min)(a_budgetMS, kMaxBudgetMS) : kMinBudgetMS;

		// Budget shifted toward function messages & update window because event-based suspension
		// eliminates almost all per-frame polling in ProcessResumeQueue.
		// Calls held from the previous Update share the message budget: they run first, as vanilla runs every
		// waiting native call in its message phase, and messages get what is left, at least half of it.
		constexpr float kMessageBudgetFrac = 0.65f;
		constexpr float kMinMessageShare = 0.5f;
		constexpr float kResetBudgetFrac = 0.047f;
		constexpr float kResumeBudgetFrac = 0.15f;
		// Stacks frozen for a save or load thaw with the share vanilla gives its whole resume phase, so scripts
		// restored from a save start as soon as the game is back.
		constexpr float kThawBudgetFrac = 0.40f;
		constexpr float kArrayCleanupBudgetFrac = 0.039f;
		constexpr float kStructCleanupBudgetFrac = 0.04f;
		constexpr float kUnneededObjCleanupBudgetFrac = 0.029f;
		constexpr float kObjectCleanupBudgetFrac = 0.04f;

		const float messagePoolBudget = kMessageBudgetFrac * a_budgetMS;
		const float resetBudget = kResetBudgetFrac * a_budgetMS;
		const float resumeBudget = kResumeBudgetFrac * a_budgetMS;
		const float arrayCleanupBudget = kArrayCleanupBudgetFrac * a_budgetMS;
		const float structCleanupBudget = kStructCleanupBudgetFrac * a_budgetMS;
		const float unneededObjBudget = kUnneededObjCleanupBudgetFrac * a_budgetMS;
		const float objectCleanupBudget = kObjectCleanupBudgetFrac * a_budgetMS;

		bool       shouldSendStatsEvent = false;
		StatsEvent event{};

		const auto updateStart = std::chrono::steady_clock::now();

		{
			BSAutoLock freezeGuard(VMLayout::FrozenStacksLock(vm_));
			auto&      freezeState = VMLayout::FreezeState(vm_);
			const bool isFreezingOrFrozen =
				freezeState == VirtualMachine::FreezeState::kFreezing ||
				freezeState == VirtualMachine::FreezeState::kFrozen;

			if (!vm_->clientVM || !vm_->clientVM->IsVMFrozen()) {
				if (isFreezingOrFrozen) {
					BSScriptUtil::PostVMMessage(vm_, ErrorLogger::Severity::kInfo, "VM is thawing...");

					BSAutoLock runningGuard(VMLayout::RunningStacksLock(vm_));
					for (const auto& [stackID, stack] : VMLayout::AllRunningStacks(vm_)) {
						if (stack && stack->state != Stack::State::kRunning) {
							stack->freezeState = Stack::FreezeState::kUnfrozen;
						}
					}

					freezeState = VirtualMachine::FreezeState::kNotFrozen;
				}

				// Scripts this Update resumes wake their workers once per phase rather than once per call.
				WakeBatch wakeBatch(taskletManager_);

				// Calls moved here from the previous Update run first, so each is the first call on its object.
				BeginPacingUpdate();
				taskletManager_.BeginUpdate();
				{
					BSAutoLock runningGuard(VMLayout::RunningStacksLock(vm_));
					firstStackIDThisUpdate_ = VMLayout::NextStackID(vm_);
				}
				if (phasesSinceUpdate_.exchange(0, std::memory_order_relaxed) == 0) {
					// No tasklet phase ran since the last Update; calls parked for one run here instead.
					auto parked = suspendedStackManager_.TakeTaskletPhaseStacks();
					for (auto& entry : parked) {
						AttemptStackResume(entry, false);
					}
					if (diagEnabled_) {
						diag_.phaseFallbackResumed.fetch_add(parked.size(), std::memory_order_relaxed);
					}
				}
				// Match vanilla VirtualMachine::Update phase order: Reset -> Messages -> Resume -> Cleanup,
				// followed by the remaining-budget UpdateWindow for worker native hand-overs. Running held calls and
				// queued messages before ProcessResumeQueue ensures calls queued by the previous frame's scripts
				// execute before stacks suspended on the same objects are resumed.
				Addresses::VMProcessResetQueue(vm_, resetBudget);

				const float heldCallsMS = ProcessNextUpdateStacks(messagePoolBudget);
				taskletManager_.FlushWakes();
				const float messageBudget = (std::max)(messagePoolBudget - heldCallsMS, kMinMessageShare * messagePoolBudget);
				if (diagEnabled_) {
					diag_.heldUs.fetch_add(static_cast<std::uint64_t>(heldCallsMS * 1000.0f), std::memory_order_relaxed);
				}

				const auto messageStart = std::chrono::steady_clock::now();
				ProcessMessageQueue(messageBudget, event.runningStacksCount, event.functionMsgCount);
				const auto messageDrainUs = std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now() - messageStart).count();

				const auto resumeStart = std::chrono::steady_clock::now();
				ProcessResumeQueue(resumeBudget, kThawBudgetFrac * a_budgetMS, event.suspendedStacksCount);
				taskletManager_.FlushWakes();
				if (diagEnabled_) {
					diag_.resumeUs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
						std::chrono::steady_clock::now() - resumeStart).count()), std::memory_order_relaxed);
				}

				{
					using fn_array_t = void (*)(VirtualMachine*, float);
					using fn_struct_t = void (*)(VirtualMachine*, float);
					using fn_obj_t = void (*)(VirtualMachine*, float, std::uint32_t&);
					static REL::Relocation<fn_array_t>  fnArrayCleanup{ Addresses::VM_ProcessArrayCleanup };
					static REL::Relocation<fn_struct_t> fnStructCleanup{ Addresses::VM_ProcessStructCleanup };
					static REL::Relocation<fn_obj_t>    fnObjCleanup{ Addresses::VM_ProcessObjectCleanup };

					fnArrayCleanup(vm_, arrayCleanupBudget);
					fnStructCleanup(vm_, structCleanupBudget);
					Addresses::VMProcessUnneededObjectCleanup(vm_, unneededObjBudget);
					fnObjCleanup(vm_, objectCleanupBudget, event.detachedObjectCount);
				}

				// Serve natives handed over from decoupled workers for the remainder of the Update budget, and keep
				// running prepared calls and messages while workers have nothing to hand over.
				const auto windowStart = std::chrono::steady_clock::now();
				{
					OpenUpdateWindow();
					const util::scope_exit closeWindow{ [this]() noexcept { CloseUpdateWindow(); } };
					ProcessUpdateWindow(a_budgetMS, updateStart);
				}
				if (diagEnabled_) {
					const auto windowUs = std::chrono::duration_cast<std::chrono::microseconds>(
						std::chrono::steady_clock::now() - windowStart).count();
					diag_.messageUs.fetch_add(static_cast<std::uint64_t>(messageDrainUs + windowUs), std::memory_order_relaxed);
				}

				// Unload any types queued for unload that are no longer referenced externally.
				{
					BSAutoLock typeGuard(vm_->typeInfoLock);
					for (std::uint32_t i = 0; i < vm_->typesToUnload.size();) {
						auto& typePtr = vm_->typesToUnload[i];
						if (typePtr && typePtr->QRefCount() > 2) {
							++i;
							continue;
						}
						if (typePtr) {
							BSTSmartPointer<ObjectTypeInfo> mapped{};
							if (const auto it = vm_->objectTypeMap.find(typePtr->name); it != vm_->objectTypeMap.end()) {
								mapped = it->second;
							}
							if (mapped == typePtr) {
								vm_->objectTypeMap.erase(typePtr->name);
							}
						}
						vm_->typesToUnload.erase(vm_->typesToUnload.begin() + i);
					}
					if (vm_->typesToUnload.empty()) {
						vm_->typesToUnload.shrink_to_fit();
					}
				}

				shouldSendStatsEvent = true;
			} else if (!isFreezingOrFrozen) {
				RequeueDeferredStarts();
				BSScriptUtil::PostVMMessage(vm_, ErrorLogger::Severity::kInfo, "VM is freezing...");
				BSAutoLock runningGuard(VMLayout::RunningStacksLock(vm_));
				for (const auto& [stackID, stack] : VMLayout::AllRunningStacks(vm_)) {
					if (stack) {
						stack->freezeState = Stack::FreezeState::kFreezing;
					}
				}
				freezeState = VirtualMachine::FreezeState::kFreezing;
			} else if (AllStacksFrozen() && freezeState != VirtualMachine::FreezeState::kFrozen) {
				BSScriptUtil::PostVMMessage(vm_, ErrorLogger::Severity::kInfo, "VM is frozen");
				freezeState = VirtualMachine::FreezeState::kFrozen;
			}
		}

		if (shouldSendStatsEvent) {
			static_cast<BSTEventSource<StatsEvent>*>(vm_)->Notify(event);
		}

		if (diagEnabled_) {
			const auto now = std::chrono::steady_clock::now();
			diag_.updates.fetch_add(1, std::memory_order_relaxed);
			diag_.updateUs.fetch_add(static_cast<std::uint64_t>(
				std::chrono::duration_cast<std::chrono::microseconds>(now - updateStart).count()), std::memory_order_relaxed);
			if (now - diagLastReport_ >= std::chrono::seconds(2)) {
				ReportDiagnostics();
				diagLastReport_ = now;
			}
		}
	}

	bool OpenPapyrusVM::CanRunInlineInTaskletPhase(const IFunction* a_function)
	{
		// Natives the game or a plugin marks callable from tasklets, which vanilla runs inside its tasklet jobs on game
		// threads; polling readers keep their frame spacing. Only a game thread (the phase's job thread) runs them.
		return a_function && a_function->GetIsNative() && a_function->CanBeCalledFromTasklets() &&
		       !BSScriptUtil::IsUsedForPolling(a_function) &&
		       !BSScriptUtil::QueuesDeferredConsoleCommand(a_function);
	}

	IFunction::CallResult OpenPapyrusVM::CallNativeSerialized(
		IFunction*                    a_function,
		const BSTSmartPointer<Stack>& a_stack,
		bool                          a_inScriptTasklet)
	{
		// While the tasklet phase is open, a native the update thread runs waits for the natives running inline in it and
		// keeps them waiting until it returns, so it never overlaps them.
		std::unique_lock<std::shared_mutex> serial(phaseLock_, std::defer_lock);
		if (t_exclusiveNativeDepth == 0 && t_inlineNativeDepth == 0 && taskletPhaseOpen_.load(std::memory_order_acquire)) {
			serial.lock();
		}
		++t_exclusiveNativeDepth;
		const util::scope_exit leave{ []() noexcept { --t_exclusiveNativeDepth; } };
		return a_function->Call(a_stack, *vm_->errorLogger, *vm_, a_inScriptTasklet);
	}

	bool OpenPapyrusVM::HasWorkForTaskletPhase()
	{
		const auto requests = updateRequests_.load(std::memory_order_acquire);
		if (requests != nullptr && requests != UpdateWindow::Closed()) {
			return true;
		}
		{
			BSAutoLock guard(vm_->funcQueueLock);
			if (vm_->uiWaitingFunctionMessages != 0) {
				return true;
			}
		}
		return taskletManager_.HasWork();
	}

	void OpenPapyrusVM::AddTaskletPhaseJob(RE::BSScript::JobList& a_jobList)
	{
		if (diagEnabled_) {
			diag_.tasksToJobsCalls.fetch_add(1, std::memory_order_relaxed);
		}
		taskletPhaseSeen_.store(true, std::memory_order_relaxed);
		if (!taskletManager_.HasWork() && !suspendedStackManager_.HasTaskletPhaseStacks()) {
			return;
		}
		{
			BSAutoLock freezeGuard(VMLayout::FrozenStacksLock(vm_));
			if (VMLayout::FreezeState(vm_) != VirtualMachine::FreezeState::kNotFrozen) {
				return;
			}
		}
		using AddJob_t = void (*)(RE::BSScript::JobList*, void (*)(void*), void*, std::uint64_t);
		static REL::Relocation<AddJob_t> addJob{ Addresses::JobList_AddJob };
		addJob(&a_jobList, &OpenPapyrusVM::TaskletPhaseJob, this, 0);
		if (diagEnabled_) {
			diag_.phaseJobsAdded.fetch_add(1, std::memory_order_relaxed);
		}
	}

	void OpenPapyrusVM::TaskletPhaseJob(void* a_engine)
	{
		static_cast<OpenPapyrusVM*>(a_engine)->RunTaskletPhase();
	}

	void OpenPapyrusVM::RunTaskletPhase()
	{
		// Runs as a job beside the game's own tasklet jobs. Vanilla's 1.2 ms default tasklet budget bounds it.
		// Track the whole phase under TaskletManager execution barriers so SaveGame/LoadGame/DropAllRunningData wait
		// for both AttemptStackResume and carried tasklets to finish and return their state before touching the VM.
		if (!taskletManager_.TryBeginExternalExecution()) {
			return;
		}
		const util::scope_exit leavePhase{ [this]() noexcept { taskletManager_.EndExternalExecution(); } };

		using Clock = std::chrono::steady_clock;
		constexpr auto kMaxPhase = std::chrono::microseconds(1200);
		const auto     start = Clock::now();

		{
			std::unique_lock<std::shared_mutex> serial(phaseLock_);
			taskletPhaseOpen_.store(true, std::memory_order_release);
		}
		phasesSinceUpdate_.fetch_add(1, std::memory_order_relaxed);

		std::uint32_t pauses = UpdateWindow::kMinPauses;
		bool          noWork = false;
		bool          stopped = false;
		// Scripts this job resumes continue here, on a game thread, as vanilla's tasklet jobs run them: their next calls
		// to game natives callable from tasklets run inline too. Whatever is left when the phase ends goes to workers.
		std::deque<BSTSmartPointer<CodeTasklet>> carried;
		TaskletManager::CollectPushesOnThisThread(&carried);
		while (Clock::now() - start < kMaxPhase && !taskletManager_.IsStopping()) {
			// Calls parked for this phase run first, on this job thread.
			auto parked = suspendedStackManager_.TakeTaskletPhaseStacks();
			std::size_t next = 0;
			for (; next < parked.size(); ++next) {
				if (Clock::now() - start >= kMaxPhase || taskletManager_.IsStopping()) {
					break;
				}
				AttemptStackResume(parked[next], true);
			}
			if (diagEnabled_) {
				diag_.phaseResumed.fetch_add(next, std::memory_order_relaxed);
			}
			if (next < parked.size()) {
				suspendedStackManager_.ReturnTaskletPhaseStacks(parked, next);
				break;
			}
			bool ranCarried = false;
			while (!carried.empty() && Clock::now() - start < kMaxPhase && !taskletManager_.IsStopping()) {
				auto tasklet = std::move(carried.front());
				carried.pop_front();
				if (!taskletManager_.RunTaskletHere(tasklet)) {
					carried.push_front(std::move(tasklet));
					stopped = true;
					break;
				}
				ranCarried = true;
			}
			if (stopped || taskletManager_.IsStopping()) {
				break;
			}
			if (!parked.empty() || ranCarried) {
				pauses = UpdateWindow::kMinPauses;
				continue;
			}
			if (!taskletManager_.HasWork()) {
				noWork = true;
				break;
			}
			for (std::uint32_t i = 0; i < pauses; ++i) {
				_mm_pause();
			}
			pauses = (std::min)(pauses * 2u, UpdateWindow::kMaxPauses);
		}
		TaskletManager::CollectPushesOnThisThread(nullptr);
		{
			WakeBatch wakeBatch(taskletManager_);
			for (auto& tasklet : carried) {
				taskletManager_.PushTask(tasklet.get());
			}
		}
		if (diagEnabled_) {
			diag_.phaseRuns.fetch_add(1, std::memory_order_relaxed);
			if (noWork) {
				diag_.phaseEndedNoWork.fetch_add(1, std::memory_order_relaxed);
			}
		}
		{
			std::unique_lock<std::shared_mutex> serial(phaseLock_);
			taskletPhaseOpen_.store(false, std::memory_order_release);
		}
		if (diagEnabled_) {
			diag_.taskletPhaseUs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
				Clock::now() - start).count()), std::memory_order_relaxed);
		}
	}

	void OpenPapyrusVM::UpdateTasklets(float a_budgetMS)
	{
		// Fallout 4 runs script tasklets here, on the main thread right after Update, for fExtraTaskletBudgetMS.
		// Workers run the scripts, so this time serves their native calls and queued messages instead, and lets
		// workers run game natives callable from tasklets inline. Skipped when nothing is waiting.
		// The game calls this with its tasklet budget; a value that is not a number or absurdly large (another plugin's
		// hook, an unset register) must neither skip the phase forever nor hold the main thread.
		if (!(a_budgetMS > 0.0f) || !HasWorkForTaskletPhase()) {
			return;
		}
		a_budgetMS = (std::min)(a_budgetMS, 50.0f);
		{
			BSAutoLock freezeGuard(VMLayout::FrozenStacksLock(vm_));
			if (VMLayout::FreezeState(vm_) != VirtualMachine::FreezeState::kNotFrozen ||
				(vm_->clientVM && vm_->clientVM->IsVMFrozen())) {
				return;
			}
		}

		using Clock = std::chrono::steady_clock;
		const auto start = Clock::now();
		const auto deadline = start + std::chrono::microseconds(static_cast<std::int64_t>(a_budgetMS * 1000.0f));

		{
			std::unique_lock<std::shared_mutex> serial(phaseLock_);
			taskletPhaseOpen_.store(true, std::memory_order_release);
		}
		OpenUpdateWindow();

		std::uint32_t   pauses = UpdateWindow::kMinPauses;
		FunctionMessage message{};
		WakeBatch       wakeBatch(taskletManager_);
		while (Clock::now() < deadline) {
			bool worked = suspendedStackManager_.HasPreparedCalls() && ProcessPreparedCalls(deadline) != 0;
			if (RunNextFunctionMessage(message)) {
				worked = true;
			}
			taskletManager_.FlushWakes();

			if (auto* pending = updateRequests_.load(std::memory_order_acquire);
				pending != nullptr && pending != UpdateWindow::Closed()) {
				auto* list = updateRequests_.exchange(nullptr, std::memory_order_acq_rel);
				if (list == UpdateWindow::Closed()) {
					updateRequests_.store(UpdateWindow::Closed(), std::memory_order_release);
					break;
				}
				if (list != nullptr) {
					ServeUpdateRequests(list);
					worked = true;
				}
			}

			if (worked) {
				pauses = UpdateWindow::kMinPauses;
				continue;
			}
			if (!taskletManager_.HasWork()) {
				break;
			}
			for (std::uint32_t i = 0; i < pauses; ++i) {
				if (updateRequests_.load(std::memory_order_relaxed) != nullptr) {
					break;
				}
				_mm_pause();
			}
			pauses = (std::min)(pauses * 2u, UpdateWindow::kMaxPauses);
		}

		CloseUpdateWindow();
		{
			std::unique_lock<std::shared_mutex> serial(phaseLock_);
			taskletPhaseOpen_.store(false, std::memory_order_release);
		}
		if (diagEnabled_) {
			diag_.taskletPhaseUs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
				Clock::now() - start).count()), std::memory_order_relaxed);
		}
	}

	OpenPapyrusVM::FunctionCallStatus OpenPapyrusVM::AttemptFunctionCall(
		Stack*                                 a_stack,
		const BSTSmartPointer<IFuncCallQuery>& a_query,
		bool                                   a_callingFromTasklets,
		PreparedCall*                          a_prepared)
	{
		if (!a_stack) {
			return FunctionCallStatus::kStalled;
		}

		const BSTSmartPointer<Stack> heldStack{ a_stack };
		auto* const                  bindInterface = static_cast<IVMObjectBindInterface*>(vm_);

		IFuncCallQuery::CallType        callType{};
		BSTSmartPointer<ObjectTypeInfo> objectTypeInfo{};
		BSFixedString                   fnName;
		Variable                        functionSelf{};
		BSScrapArray<Variable>          args{};

		using StepClock = std::chrono::steady_clock;
		const bool            measureSteps = diagEnabled_ && !a_callingFromTasklets;
		StepClock::time_point stepMarks[6]{};
		const auto            markStep = [&](std::size_t a_step) {
			if (measureSteps) {
				stepMarks[a_step] = StepClock::now();
			}
		};
		markStep(0);

		const auto failCall = [&]() -> FunctionCallStatus {
			heldStack->returnValue.reset();
			return AttemptFunctionReturn(heldStack.get(), false, a_callingFromTasklets) ?
			           FunctionCallStatus::kComplete :
			           FunctionCallStatus::kStalled;
		};

		// Stack depth cap: refuse runaway recursion at 2,000 frames.
		if (heldStack->frames >= SlabMemoryPagePolicy::MAX_STACK_DEPTH) {
			BSScriptUtil::PostStackError(vm_, heldStack.get(), ErrorLogger::Severity::kError,
				"Stack overflow - returning None");
			return failCall();
		}

		// 1. Query function call info (a call prepared on a worker brings it along)
		if (a_prepared) {
			callType = a_prepared->callType;
			objectTypeInfo = std::move(a_prepared->objectTypeInfo);
			fnName = std::move(a_prepared->fnName);
			functionSelf = a_prepared->self;
			args.reserve(static_cast<std::uint32_t>(a_prepared->args.size()));
			for (auto& arg : a_prepared->args) {
				args.push_back(std::move(arg));
			}
			a_prepared->args.clear();
		} else if (!a_query || !a_query->GetFunctionCallInfo(callType, objectTypeInfo, fnName, functionSelf, args)) {
			BSScriptUtil::PostStackError(vm_, heldStack.get(), ErrorLogger::Severity::kError,
				"Unable to obtain function call information - returning None");
			return failCall();
		}
		markStep(1);

		// 2. Null self check on non-static call
		const BSTSmartPointer<Object> functionSelfObj = functionSelf.is<Object>() ? get<Object>(functionSelf) : nullptr;
		const bool                    selfIsNull = (functionSelfObj == nullptr);
		if (callType != IFuncCallQuery::CallType::kStatic && selfIsNull) {
			BSScriptUtil::PostStackErrorLazy(vm_, heldStack.get(), ErrorLogger::Severity::kError, [&]() {
				return std::format("Cannot call {}() on a None object, aborting function call", fnName.c_str());
			});
			return failCall();
		}

		// 3. Invalid object check
		if (!selfIsNull && !functionSelfObj->IsValid()) {
			BSScriptUtil::PostStackErrorLazy(vm_, heldStack.get(), ErrorLogger::Severity::kError, [&]() {
				return std::format("{}.{}() being called on an invalid object, aborting function call",
					objectTypeInfo ? objectTypeInfo->name.c_str() : "<null>", fnName.c_str());
			});
			return failCall();
		}

		const auto* const             topFrame = heldStack->top;
		const BSTSmartPointer<Object> topSelfObj =
			(topFrame != nullptr && topFrame->self.is<Object>()) ? get<Object>(topFrame->self) : nullptr;

		// Keep topSelfObj locked while acquiring functionSelfObj and deciding whether this call runs now or parks
		// for scheduling (kNextUpdate, kTaskletPhase, preparedCalls_, VMQueueFunctionCall, kFailedRetry). Releasing
		// topSelfObj only when contending on functionSelfObj, waiting on OnInit/OOM, entering a new script frame
		// (kSetupForVM), or suspending on a latent native (kInProgress) prevents waiters on topSelfObj from jumping
		// ahead of an unexecuted call (e.g. OnEffectFinish running before OnEffectStart's SetValue, or SS2 upgrade
		// checks reading stale state while SetLevel waits for Utility.GetCurrentGameTime).
		bool releasedCallerLock = false;
		bool tookCalleeLock = false;

		const auto releaseCallerLock = [&]() {
			if (!releasedCallerLock && topSelfObj != nullptr && topSelfObj != functionSelfObj) {
				Addresses::ObjectUnlockForRunning(topSelfObj.get(), heldStack.get());
				releasedCallerLock = true;
			}
		};

		const auto releaseTakenLock = [&]() {
			if (tookCalleeLock && functionSelfObj != nullptr) {
				Addresses::ObjectUnlockForRunning(functionSelfObj.get(), heldStack.get());
				tookCalleeLock = false;
			}
		};

		// Notify parked waiters for any object whose lock became free on exit from this call.
		const util::scope_exit notifyFreeObjects{ [&]() noexcept {
			if (!suspendedStackManager_.HasObjectWaiters()) {
				return;
			}
			if (topSelfObj && BSScriptUtil::IsObjectFreeToLock(topSelfObj.get())) {
				suspendedStackManager_.OnObjectFree(topSelfObj, a_callingFromTasklets);
			}
			if (functionSelfObj && functionSelfObj != topSelfObj && BSScriptUtil::IsObjectFreeToLock(functionSelfObj.get())) {
				suspendedStackManager_.OnObjectFree(functionSelfObj, a_callingFromTasklets);
			}
		} };

		// 4. Initialization wait check (unlock caller's self object before queueing/suspending to prevent OnInit deadlocks).
		if (!selfIsNull) {
			const bool isInitStack =
				heldStack->stackType == BSScriptUtil::kStackTypeInitialize ||
				heldStack->stackType == BSScriptUtil::kStackTypePropertyInitialize;

			if (!functionSelfObj->IsConstructed() || (!functionSelfObj->IsInitialized() && !isInitStack)) {
				if (topSelfObj != nullptr) {
					Addresses::ObjectUnlockForRunning(topSelfObj.get(), heldStack.get());
					releasedCallerLock = true;
				}
				if (!a_callingFromTasklets) {
					Addresses::StackSetState(heldStack.get(), Stack::State::kWaitingInOtherStackForCall, bindInterface);
					const auto reason = isInitStack ? SuspendReason::kOther : SuspendReason::kObjectInit;
					SuspendStack(heldStack, a_query, { .reason = reason, .object = functionSelfObj });
					return FunctionCallStatus::kStalled;
				}
				Addresses::VMQueueFunctionCall(vm_, heldStack.get(), a_query);
				return FunctionCallStatus::kStalled;
			}
		}

		// 5. Acquire callee's object lock (non-blocking TryLock while still holding topSelfObj; only release
		//    topSelfObj on contention to prevent AB-BA deadlocks, then retry once).
		if (functionSelfObj != nullptr && functionSelfObj != topSelfObj) {
			if (Addresses::ObjectTryLockForRunning(functionSelfObj.get(), heldStack.get())) {
				tookCalleeLock = true;
			} else {
				if (topSelfObj != nullptr) {
					releaseCallerLock();
					tookCalleeLock = Addresses::ObjectTryLockForRunning(functionSelfObj.get(), heldStack.get());
				}
				if (!tookCalleeLock) {
					if (!a_callingFromTasklets) {
						Addresses::StackSetState(heldStack.get(), Stack::State::kWaitingInOtherStackForCall, bindInterface);
						SuspendStack(heldStack, a_query, { .reason = SuspendReason::kObjectFree, .object = functionSelfObj });
					} else {
						Addresses::VMQueueFunctionCall(vm_, heldStack.get(), a_query);
					}
					return FunctionCallStatus::kStalled;
				}
			}
		}
		markStep(2);

		const auto abortCall = [&]() -> FunctionCallStatus {
			releaseTakenLock();
			return failCall();
		};

		// 6. Resolve target function (a prepared call keeps the one found on the worker while the object's state holds)
		BSTSmartPointer<ObjectTypeInfo> targetTypeInfo{};
		BSTSmartPointer<IFunction>      function{};
		const bool                      usePreparedFunction =
			a_prepared && a_prepared->function &&
			(callType == IFuncCallQuery::CallType::kStatic ||
				(callType == IFuncCallQuery::CallType::kMember && functionSelfObj &&
					functionSelfObj->currentState.data() == a_prepared->selfState.data()));

		if (usePreparedFunction) {
			function = std::move(a_prepared->function);
		} else switch (callType) {
		case IFuncCallQuery::CallType::kMember:
			if (!Addresses::VMGetMethod(vm_, objectTypeInfo, fnName, functionSelfObj->currentState, targetTypeInfo, function) || !function) {
				BSScriptUtil::PostStackErrorLazy(vm_, heldStack.get(), ErrorLogger::Severity::kError, [&]() {
					return std::format("Method {} not found on {}. Aborting call and returning None",
						fnName.c_str(), objectTypeInfo ? objectTypeInfo->name.c_str() : "<null>");
				});
				return abortCall();
			}
			SetVariableObjectTyped(functionSelf, functionSelfObj, targetTypeInfo.get());
			break;

		case IFuncCallQuery::CallType::kStatic:
			if (!objectTypeInfo || !Addresses::ObjectTypeInfoGetStaticFunction(objectTypeInfo.get(), fnName, function, true) || !function) {
				BSScriptUtil::PostStackErrorLazy(vm_, heldStack.get(), ErrorLogger::Severity::kError, [&]() {
					return std::format("Static function {} not found on object {}. Aborting call and returning None",
						fnName.c_str(), objectTypeInfo ? objectTypeInfo->name.c_str() : "<null>");
				});
				return abortCall();
			}
			break;

		case IFuncCallQuery::CallType::kGetter:
		case IFuncCallQuery::CallType::kSetter:
			{
				PropertyTypeInfo propInfo{};
				if (!objectTypeInfo || !Addresses::VMGetProperty(vm_, objectTypeInfo, fnName.c_str(), targetTypeInfo, propInfo)) {
					BSScriptUtil::PostStackErrorLazy(vm_, heldStack.get(), ErrorLogger::Severity::kError, [&]() {
						return std::format("Property {} not found on {}. Aborting call and returning None",
							fnName.c_str(), objectTypeInfo ? objectTypeInfo->name.c_str() : "<null>");
					});
					return abortCall();
				}
				SetVariableObjectTyped(functionSelf, functionSelfObj, targetTypeInfo.get());

				if (callType == IFuncCallQuery::CallType::kGetter) {
					Addresses::PropertyGetGetFunction(&propInfo, function);
				} else {
					Addresses::PropertyGetSetFunction(&propInfo, function);
				}

				if (!function) {
					BSScriptUtil::PostStackErrorLazy(vm_, heldStack.get(), ErrorLogger::Severity::kError, [&]() {
						return std::format("Property {} for property {} not found on {}. Aborting call and returning None",
							callType == IFuncCallQuery::CallType::kGetter ? "getter" : "setter",
							fnName.c_str(), objectTypeInfo->name.c_str());
					});
					return abortCall();
				}
				break;
			}

		default:
			break;
		}
		markStep(3);

		// 7. Natives run on game threads only: the Update thread (inline during Update or handed over via the Update
		//    window), or, for game natives callable from tasklets, the game job thread that runs the tasklet phase, as
		//    Fallout 4 runs them inside tasklets at that point. Game code keeps per-thread state that only game threads
		//    set up (Havok's memory router, for one), so a worker never runs a native itself: it hands the call over or
		//    parks it for the phase. Script functions remain runnable on workers.
		const bool          functionCallableFromTasklets = function->CanBeCalledFromTasklets() && !function->GetIsNative();
		const bool          inlineInTaskletPhase = a_callingFromTasklets && !TaskletManager::IsWorkerThread() &&
		                                  taskletPhaseOpen_.load(std::memory_order_acquire) &&
		                                  CanRunInlineInTaskletPhase(function.get());
		// Only a worker waits for the update window; a game job thread running a script queues the call instead.
		const bool          handOverToUpdateThread = a_callingFromTasklets && TaskletManager::IsWorkerThread() &&
		                                    !functionCallableFromTasklets &&
		                                    !inlineInTaskletPhase && t_inlineNativeDepth == 0 && IsUpdateWindowOpen();
		const std::uint64_t pacingKey = GetPacingKey(functionSelfObj.get(), function.get(), heldStack.get());

		const auto parkUntilNextUpdate = [&]() -> FunctionCallStatus {
			releaseTakenLock();
			Addresses::StackSetState(heldStack.get(), Stack::State::kRetryCall, bindInterface);
			SuspendStack(heldStack, a_query, { .reason = SuspendReason::kNextUpdate });
			return FunctionCallStatus::kStalled;
		};

		// Any stack that queued a deferred console command (such as ConsoleUtil.ExecuteCommand) waits until Main::Update
		// drains Fallout 4's console command queue before running subsequent native calls, including across load screens.
		if (IsStackConsoleFenced(heldStack.get(), function.get())) {
			return parkUntilNextUpdate();
		}

		// A call run inline on the update thread claims its script's turn here; a handed-over call claims it when served.
		// Any other call the update thread handles for a script (a script function it starts, a native callable from
		// tasklets) also uses the script's turn for this Update.
		if (!a_callingFromTasklets) {
			if (!TryClaimUpdateTurnForCall(heldStack.get(), function.get(), pacingKey)) {
				return parkUntilNextUpdate();
			}
		}

		// Keep polling readers a frame apart so scripts polling after starting an async transition do not see stale state.
		if (handOverToUpdateThread && BSScriptUtil::IsUsedForPolling(function.get())) {
			return parkUntilNextUpdate();
		}

		// A game native callable from tasklets that finds neither the tasklet phase nor the update window open waits for
		// the next tasklet phase, as a vanilla tasklet waits for its next job, instead of a message for the update thread.
		if (a_callingFromTasklets && !inlineInTaskletPhase && !handOverToUpdateThread && !functionCallableFromTasklets &&
			t_inlineNativeDepth == 0 && taskletPhaseSeen_.load(std::memory_order_relaxed) &&
			CanRunInlineInTaskletPhase(function.get())) {
			releaseTakenLock();
			Addresses::StackSetState(heldStack.get(), Stack::State::kRetryCall, bindInterface);
			SuspendStack(heldStack, a_query, { .reason = SuspendReason::kTaskletPhase });
			return FunctionCallStatus::kStalled;
		}

		if (!a_callingFromTasklets || functionCallableFromTasklets || handOverToUpdateThread || inlineInTaskletPhase) {
			if (!usePreparedFunction && !BSScriptUtil::ValidateSignatureAndFixupNones(function, args, vm_, heldStack.get())) {
				return abortCall();
			}
			markStep(4);

			const auto pushStatus = Addresses::StackPushFrame(heldStack.get(), function, objectTypeInfo, functionSelf, args);
			markStep(5);
			if (pushStatus == kAllocSuccess) {
				IFunction::CallResult callResult{};
				if (handOverToUpdateThread) {
					bool notRun = false;
					if (!RunNativeOnUpdateThread(heldStack, function, pacingKey, callResult, notRun)) {
						// Update window closed between check and push; fall back to standard message queue.
						Addresses::StackPopFrame(heldStack.get());
						releaseTakenLock();
						Addresses::VMQueueFunctionCall(vm_, heldStack.get(), a_query);
						return FunctionCallStatus::kStalled;
					}
					if (notRun) {
						// Object already used this Update, or the window closed before the call was served.
						Addresses::StackPopFrame(heldStack.get());
						return parkUntilNextUpdate();
					}
				} else if (inlineInTaskletPhase) {
					// Inline natives run side by side, as vanilla's tasklet jobs run them; the phase only closes once
					// every one of them has returned.
					std::shared_lock<std::shared_mutex> serial(phaseLock_, std::defer_lock);
					if (t_inlineNativeDepth == 0 && t_exclusiveNativeDepth == 0) {
						serial.lock();
					}
					if (!taskletPhaseOpen_.load(std::memory_order_acquire)) {
						// The phase closed while this call was being set up; queue it for the next Update.
						serial.unlock();
						Addresses::StackPopFrame(heldStack.get());
						releaseTakenLock();
						if (diagEnabled_) {
							diag_.toMessageQueue.fetch_add(1, std::memory_order_relaxed);
						}
						Addresses::VMQueueFunctionCall(vm_, heldStack.get(), a_query);
						return FunctionCallStatus::kStalled;
					}
					++t_inlineNativeDepth;
					callResult = function->Call(heldStack, *vm_->errorLogger, *vm_, true);
					--t_inlineNativeDepth;
					if (diagEnabled_) {
						diag_.inlineNatives.fetch_add(1, std::memory_order_relaxed);
					}
				} else if (!a_callingFromTasklets && function->GetIsNative()) {
					if (diagEnabled_) {
						const auto stepNs = [&](std::size_t a_from) {
							return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
								stepMarks[a_from + 1] - stepMarks[a_from]).count());
						};
						diag_.stepCalls.fetch_add(1, std::memory_order_relaxed);
						diag_.stepQueryNs.fetch_add(stepNs(0), std::memory_order_relaxed);
						diag_.stepLockNs.fetch_add(stepNs(1), std::memory_order_relaxed);
						diag_.stepLookupNs.fetch_add(stepNs(2), std::memory_order_relaxed);
						diag_.stepCheckNs.fetch_add(stepNs(3), std::memory_order_relaxed);
						diag_.stepFrameNs.fetch_add(stepNs(4), std::memory_order_relaxed);
						const auto t0 = std::chrono::steady_clock::now();
						callResult = CallNativeSerialized(function.get(), heldStack, false);
						diag_.nativeCallNs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
							std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
						diag_.nativeCalls.fetch_add(1, std::memory_order_relaxed);
					} else {
						callResult = CallNativeSerialized(function.get(), heldStack, false);
					}
				} else {
					callResult = function->Call(heldStack, *vm_->errorLogger, *vm_, a_callingFromTasklets);
				}

				switch (callResult) {
				case IFunction::CallResult::kCompleted:
					if (measureSteps && function->GetIsNative()) {
						const auto t0 = StepClock::now();
						const bool returned = AttemptFunctionReturn(heldStack.get(), true, a_callingFromTasklets);
						diag_.stepReturnNs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
							StepClock::now() - t0).count()), std::memory_order_relaxed);
						return returned ? FunctionCallStatus::kComplete : FunctionCallStatus::kStalled;
					}
					return AttemptFunctionReturn(heldStack.get(), true, a_callingFromTasklets) ?
					           FunctionCallStatus::kComplete :
					           FunctionCallStatus::kStalled;

				case IFunction::CallResult::kSetupForVM:
					// Entering a Papyrus script frame on functionSelfObj: release topSelfObj now so the callee
					// or other stacks can access it without deadlocking.
					releaseCallerLock();
					return FunctionCallStatus::kRunning;

				case IFunction::CallResult::kInProgress:
					// Latent native started: release topSelfObj while the stack waits for the latent return.
					releaseCallerLock();
					return FunctionCallStatus::kStalled;

				case IFunction::CallResult::kFailedRetry:
					Addresses::StackPopFrame(heldStack.get());
					return parkUntilNextUpdate();

				case IFunction::CallResult::kFailedAbort:
					Addresses::StackPopFrame(heldStack.get());
					return abortCall();

				default:
					logger::critical("[OpenPapyrusF4] Unexpected IFunction::CallResult: {}"sv, static_cast<std::uint32_t>(callResult));
					spdlog::default_logger()->flush();
					F4SE::stl::report_and_fail("[OpenPapyrusF4] Unexpected IFunction::CallResult");
				}
			} else if (pushStatus == kAllocFailed) {
				BSScriptUtil::PostStackErrorLazy(vm_, heldStack.get(), ErrorLogger::Severity::kError, [&]() {
					return std::format("Unable to push new stack frame to call {}.{}()",
						objectTypeInfo ? objectTypeInfo->name.c_str() : "<null>", fnName.c_str());
				});
				return abortCall();
			} else if (pushStatus == kAllocOutOfMemory) {
				Addresses::StackSetState(heldStack.get(), Stack::State::kWaitingOnMemory, bindInterface);
				releaseTakenLock();
				releaseCallerLock();
				SuspendStack(heldStack, a_query, { .reason = SuspendReason::kOther });
				return FunctionCallStatus::kStalled;
			} else {
				BSScriptUtil::PostStackErrorLazy(vm_, heldStack.get(), ErrorLogger::Severity::kError, [&]() {
					return std::format("Stack overflow pushing frame for {}.{}() - returning None",
						objectTypeInfo ? objectTypeInfo->name.c_str() : "<null>", fnName.c_str());
				});
				return abortCall();
			}
		}

		// A native the update thread runs later: read and check it here, so that thread only locks the object, pushes
		// the frame and runs the function. The stack waits as a parked call and runs in the next message phase.
		if (function->GetIsNative() &&
			(callType == IFuncCallQuery::CallType::kMember || callType == IFuncCallQuery::CallType::kStatic)) {
			if (!BSScriptUtil::ValidateSignatureAndFixupNones(function, args, vm_, heldStack.get())) {
				return abortCall();
			}
			auto prepared = std::make_unique<PreparedCall>();
			prepared->callType = callType;
			prepared->objectTypeInfo = objectTypeInfo;
			prepared->fnName = fnName;
			prepared->self = functionSelf;
			if (functionSelfObj) {
				prepared->selfState = functionSelfObj->currentState;
			}
			prepared->function = function;
			prepared->args.reserve(args.size());
			for (const auto& arg : args) {
				prepared->args.push_back(arg);
			}
			releaseTakenLock();
			Addresses::StackSetState(heldStack.get(), Stack::State::kRetryCall, bindInterface);
			suspendedStackManager_.HoldPreparedCall({ heldStack, a_query }, std::move(prepared));
			if (diagEnabled_) {
				diag_.preparedHeld.fetch_add(1, std::memory_order_relaxed);
			}
			return FunctionCallStatus::kStalled;
		}

		releaseTakenLock();
		if (diagEnabled_) {
			diag_.toMessageQueue.fetch_add(1, std::memory_order_relaxed);
		}
		Addresses::VMQueueFunctionCall(vm_, heldStack.get(), a_query);
		return FunctionCallStatus::kStalled;
	}

	bool OpenPapyrusVM::AttemptFunctionReturn(Stack* a_stack, bool a_frameCompleted, bool a_callingFromTasklets)
	{
		if (!a_stack) {
			return false;
		}

		const BSTSmartPointer<Stack> heldStack{ a_stack };
		auto* const                  bindInterface = static_cast<IVMObjectBindInterface*>(vm_);

		const auto* const             top = a_frameCompleted ? heldStack->top : nullptr;
		const BSTSmartPointer<Object> topSelfObj =
			(top != nullptr && top->self.is<Object>()) ? get<Object>(top->self) : nullptr;

		const auto* const             callerFrame = a_frameCompleted ? (top ? top->previousFrame : nullptr) : heldStack->top;
		const BSTSmartPointer<Object> callerSelfObj =
			(callerFrame != nullptr && callerFrame->self.is<Object>()) ? get<Object>(callerFrame->self) : nullptr;

		const bool callerReady =
			callerSelfObj == nullptr ||
			callerSelfObj->IsInitialized() ||
			heldStack->stackType == BSScriptUtil::kStackTypeInitialize ||
			heldStack->stackType == BSScriptUtil::kStackTypePropertyInitialize;

		// Notify parked waiters on exit for any object whose lock became free.
		const util::scope_exit notifyFreeObjects{ [&]() noexcept {
			if (!suspendedStackManager_.HasObjectWaiters()) {
				return;
			}
			if (topSelfObj && BSScriptUtil::IsObjectFreeToLock(topSelfObj.get())) {
				suspendedStackManager_.OnObjectFree(topSelfObj, a_callingFromTasklets);
			}
			if (callerSelfObj && callerSelfObj != topSelfObj && BSScriptUtil::IsObjectFreeToLock(callerSelfObj.get())) {
				suspendedStackManager_.OnObjectFree(callerSelfObj, a_callingFromTasklets);
			}
		} };

		if (callerReady && BSScriptUtil::ExchangeObjectLock(heldStack.get(), topSelfObj.get(), callerSelfObj.get())) {
			if (a_frameCompleted) {
				Addresses::StackPopFrame(heldStack.get());
			}

			if (heldStack->frames != 0) {
				const auto owningTasklet = heldStack->owningTasklet;
				if (!owningTasklet) {
					BSScriptUtil::PostStackError(vm_, heldStack.get(), ErrorLogger::Severity::kError,
						"Unable to resume function (missing tasklet information) - returning None");
					heldStack->returnValue.reset();
					Addresses::VMQueueReturn(vm_, heldStack.get());
					return false;
				}
				if (a_callingFromTasklets) {
					return true;
				}
				owningTasklet->resumeReason = CodeTasklet::ResumeReason::kFunctionReturn;
				PushTask(owningTasklet.get());
				return false;
			}

			// Final frame returned: Stack::SetState(kFinished) invokes stack->callback and unbinds stack->objToUnbind.
			Addresses::StackSetState(heldStack.get(), Stack::State::kFinished, bindInterface);
			Addresses::VMCleanUpStack(vm_, heldStack.get());

			if (topSelfObj) {
				if (heldStack->stackType != BSScriptUtil::kStackTypePropertyInitialize) {
					if (heldStack->stackType == BSScriptUtil::kStackTypeInitialize) {
						topSelfObj->initialized = 1;
					}
				} else if (topSelfObj->remainingPropsToInit > 0) {
					topSelfObj->remainingPropsToInit -= 1;
					if (topSelfObj->remainingPropsToInit == 0) {
						Addresses::VMCallOnInit(vm_, topSelfObj);
					}
				}
			}
			return false;
		}

		if (a_callingFromTasklets) {
			Addresses::VMQueueReturn(vm_, heldStack.get());
		} else {
			const auto waitState = a_frameCompleted ?
			                           Stack::State::kWaitingInOtherStackForReturn :
			                           Stack::State::kWaitingInOtherStackForReturnNoPop;
			Addresses::StackSetState(heldStack.get(), waitState, bindInterface);
			SuspendStack(
				heldStack,
				nullptr,
				{ .reason = callerReady ? SuspendReason::kObjectFree : SuspendReason::kObjectInit,
				  .object = callerSelfObj });
		}
		return false;
	}

	bool OpenPapyrusVM::AllStacksFrozen() const
	{
		if (taskletPhaseOpen_.load(std::memory_order_acquire) ||
			const_cast<TaskletManager&>(taskletManager_).IsExecuting()) {
			return false;
		}

		// Matches Fallout 4's exact lock acquisition order (frozenStacksLock -> runningStacksLock ->
		// suspendQueueLock -> funcQueueLock) for a single atomic snapshot across all 4 queues.
		// BSSpinLock is re-entrant on the owning thread, so calling from Update() is safe.
		BSAutoLock freezeGuard(VMLayout::FrozenStacksLock(vm_));
		BSAutoLock runningGuard(VMLayout::RunningStacksLock(vm_));
		BSAutoLock suspendGuard(VMLayout::SuspendQueueLock(vm_));
		BSAutoLock funcGuard(vm_->funcQueueLock);

		const std::uint32_t runningCount = VMLayout::AllRunningStacks(vm_).size();
		const std::uint32_t waitingLatentCount = VMLayout::WaitingLatentReturns(vm_).size();
		const std::uint32_t pendingFuncMsgs = vm_->uiWaitingFunctionMessages;
		const std::uint32_t suspendedCount =
			EstimateVanillaQueueCount(VMLayout::StacksToSuspend(vm_)) +
			VMLayout::StacksToSuspendOverflow(vm_)->size() +
			EstimateVanillaQueueCount(VMLayout::StacksToResume(vm_)) +
			VMLayout::StacksToResumeOverflow(vm_)->size() +
			suspendedStackManager_.GetCurrentSuspendedStackCount();

		return runningCount <= (VMLayout::FrozenStacksCount(vm_) + waitingLatentCount + suspendedCount + pendingFuncMsgs);
	}

	void OpenPapyrusVM::SuspendStack(
		const BSTSmartPointer<Stack>&          a_stack,
		const BSTSmartPointer<IFuncCallQuery>& a_query,
		const SuspendedStackManager::SuspendDetails& a_details)
	{
		SuspendedStack entry{ a_stack, a_query };
		if (diagEnabled_) {
			(a_details.reason == SuspendReason::kNextUpdate       ? diag_.parkedNextUpdate :
			 a_details.reason == SuspendReason::kTaskletPhase     ? diag_.parkedTaskletPhase :
			                                                         diag_.parkedOther)
				.fetch_add(1, std::memory_order_relaxed);
		}
		suspendedStackManager_.SuspendStack(entry, a_details);
	}

	void OpenPapyrusVM::AttemptStackResume(SuspendedStack& a_suspendedStack, bool a_callingFromTasklets, PreparedCall* a_prepared)
	{
		const auto heldStack = a_suspendedStack.stack;
		if (!heldStack) {
			return;
		}

		auto* const bindInterface = static_cast<IVMObjectBindInterface*>(vm_);

		const auto resumeTaskletAfterReturn = [&]() {
			const auto owningTasklet = heldStack->owningTasklet;
			if (!owningTasklet) {
				BSScriptUtil::PostStackError(vm_, heldStack.get(), ErrorLogger::Severity::kError,
					"Unable to resume function (missing tasklet information) - returning None");
				heldStack->returnValue.reset();
				Addresses::VMQueueReturn(vm_, heldStack.get());
				return;
			}
			owningTasklet->resumeReason = CodeTasklet::ResumeReason::kFunctionReturn;
			PushTask(owningTasklet.get());
		};

		BSTSmartPointer<Stack> verifiedStack{};
		if (!vm_->GetStackByID(heldStack->stackID, verifiedStack) || !verifiedStack) {
			return;
		}

		switch (heldStack->state.get()) {
		case Stack::State::kWaitingOnMemory:
		case Stack::State::kWaitingInOtherStackForCall:
		case Stack::State::kRetryCall:
			Addresses::StackSetState(heldStack.get(), Stack::State::kRunning, bindInterface);
			switch (AttemptFunctionCall(heldStack.get(), a_suspendedStack.funcCallQuery, a_callingFromTasklets, a_prepared)) {
			case FunctionCallStatus::kRunning:
				if (a_callingFromTasklets) {
					Addresses::VMStartScriptExecution(vm_, heldStack.get());
				}
				break;
			case FunctionCallStatus::kComplete:
				if (a_callingFromTasklets) {
					resumeTaskletAfterReturn();
				}
				break;
			case FunctionCallStatus::kStalled:
				break;
			}
			break;

		case Stack::State::kWaitingInOtherStackForReturn:
			Addresses::StackSetState(heldStack.get(), Stack::State::kRunning, bindInterface);
			if (AttemptFunctionReturn(verifiedStack.get(), true, a_callingFromTasklets) && a_callingFromTasklets) {
				resumeTaskletAfterReturn();
			}
			break;

		case Stack::State::kWaitingInOtherStackForReturnNoPop:
		case Stack::State::kRetryReturnNoPop:
			Addresses::StackSetState(heldStack.get(), Stack::State::kRunning, bindInterface);
			if (AttemptFunctionReturn(verifiedStack.get(), false, a_callingFromTasklets) && a_callingFromTasklets) {
				resumeTaskletAfterReturn();
			}
			break;

		case Stack::State::kRunning:
		case Stack::State::kFinished:
		case Stack::State::kWaitingOnLatentFunction:
		default:
			break;
		}
	}

	void OpenPapyrusVM::PrepareForSave()
	{
		RequeueDeferredStarts();
		BSAutoLock guard(VMLayout::SuspendQueueLock(vm_));
		auto*      toSuspend = VMLayout::StacksToSuspend(vm_);
		auto*      toSuspendOverflow = VMLayout::StacksToSuspendOverflow(vm_);
		auto       parked = suspendedStackManager_.ExtractAllSuspendedStacks();
		for (auto& entry : parked) {
			if (!toSuspend || !toSuspend->TryPush(entry)) {
				toSuspendOverflow->push_back(entry);
			}
		}
	}

	void OpenPapyrusVM::OnDropAllRunningData()
	{
		{
			std::lock_guard lk(deferredLock_);
			deferredStarts_.clear();
		}
		{
			std::lock_guard lk(pacingLock_);
			objectsUsedThisUpdate_.clear();
			deferredFenceStacksThisUpdate_.clear();
			hasDeferredFencedStacks_.store(false, std::memory_order_release);
			consoleFenceStacks_.clear();
			hasConsoleFencedStacks_.store(false, std::memory_order_release);
		}
		taskletManager_.ClearAllTasks();
		suspendedStackManager_.ExtractAllSuspendedStacks();
	}

	void OpenPapyrusVM::BeginLoadGameBarrier()
	{
		CloseUpdateWindow();
		if (!loadGameBarrierActive_.exchange(true, std::memory_order_acq_rel)) {
			taskletManager_.StopExecution();
		}
	}

	void OpenPapyrusVM::EndLoadGameBarrier()
	{
		if (loadGameBarrierActive_.exchange(false, std::memory_order_acq_rel)) {
			taskletManager_.StartExecution();
		}
	}

	std::uint64_t OpenPapyrusVM::GetPacingKey(const Object* a_self, const IFunction* a_function, const Stack* a_stack) const
	{
		// Member non-tasklet natives (SetOpen, PlayAnimation, TranslateTo, Enable, etc.) pace one per script per Update.
		// Static non-tasklet natives (Utility.RandomInt, MCM.GetModSetting*, UI/InstanceData/F4SE helpers) remain
		// unthrottled in the Update window so loops do not stall 1 call per frame; deferred main-thread actions
		// (ConsoleUtil.ExecuteCommand, Game.ForceFirstPerson/ThirdPerson) fence subsequent calls via
		// deferredFenceStacksThisUpdate_ instead.
		if (!a_self || !a_function || !a_function->GetIsNative() || a_function->CanBeCalledFromTasklets()) {
			return 0;
		}

		return GetStackPacingKey(a_stack);
	}

	std::uint64_t OpenPapyrusVM::GetStackPacingKey(const Stack* a_stack)
	{
		const std::uint64_t stackID = a_stack ? a_stack->stackID : 0;
		const std::uint64_t key = (stackID + 1) * 0x9E3779B97F4A7C15ull;
		return key != 0 ? key : 1;
	}

	bool OpenPapyrusVM::IsStackConsoleFenced(const Stack* a_stack, const IFunction* a_function)
	{
		if (!a_stack || !a_function || !a_function->GetIsNative() ||
			!hasConsoleFencedStacks_.load(std::memory_order_acquire) ||
			BSScriptUtil::QueuesDeferredConsoleCommand(a_function)) {
			return false;
		}
		std::lock_guard lk(pacingLock_);
		return consoleFenceStacks_.contains(a_stack->stackID);
	}

	bool OpenPapyrusVM::TryClaimUpdateTurnForCall(
		const Stack*     a_stack,
		const IFunction* a_function,
		std::uint64_t    a_pacingKey)
	{
		const bool isNative = a_function != nullptr && a_function->GetIsNative();
		const bool isNonTaskletNative = isNative && !a_function->CanBeCalledFromTasklets();
		const bool queuesConsoleCmd = a_stack != nullptr && BSScriptUtil::QueuesDeferredConsoleCommand(a_function);
		const bool queuesDeferredWork = a_stack != nullptr && BSScriptUtil::QueuesDeferredMainThreadWork(a_function);

		std::lock_guard lk(pacingLock_);
		if (a_stack != nullptr) {
			if (isNative && !queuesConsoleCmd && consoleFenceStacks_.contains(a_stack->stackID)) {
				return false;
			}
			if (isNonTaskletNative && deferredFenceStacksThisUpdate_.contains(a_stack->stackID)) {
				return false;
			}
		}
		if (a_pacingKey != 0) {
			if (!objectsUsedThisUpdate_.insert(a_pacingKey).second) {
				return false;
			}
		} else if (a_stack != nullptr) {
			objectsUsedThisUpdate_.insert(GetStackPacingKey(a_stack));
		}
		if (queuesConsoleCmd) {
			consoleFenceStacks_[a_stack->stackID] = 0;
			hasConsoleFencedStacks_.store(true, std::memory_order_release);
			objectsUsedThisUpdate_.insert(GetStackPacingKey(a_stack));
		} else if (queuesDeferredWork) {
			deferredFenceStacksThisUpdate_.insert(a_stack->stackID);
			hasDeferredFencedStacks_.store(true, std::memory_order_release);
			objectsUsedThisUpdate_.insert(GetStackPacingKey(a_stack));
		}
		return true;
	}

	bool OpenPapyrusVM::TryClaimWindowTurnForCall(
		const Stack*     a_stack,
		const IFunction* a_function,
		std::uint64_t    a_pacingKey)
	{
		const bool isNative = a_function != nullptr && a_function->GetIsNative();
		const bool isNonTaskletNative = isNative && !a_function->CanBeCalledFromTasklets();
		const bool queuesConsoleCmd = a_stack != nullptr && BSScriptUtil::QueuesDeferredConsoleCommand(a_function);
		const bool queuesDeferredWork = a_stack != nullptr && BSScriptUtil::QueuesDeferredMainThreadWork(a_function);
		const bool anyFenceActive =
			hasConsoleFencedStacks_.load(std::memory_order_acquire) ||
			hasDeferredFencedStacks_.load(std::memory_order_acquire);

		if (a_pacingKey == 0 && !queuesConsoleCmd && !queuesDeferredWork && (!anyFenceActive || !a_stack || !isNative)) {
			return true;
		}

		std::lock_guard lk(pacingLock_);
		if (a_stack != nullptr) {
			if (isNative && !queuesConsoleCmd && consoleFenceStacks_.contains(a_stack->stackID)) {
				return false;
			}
			if (isNonTaskletNative && deferredFenceStacksThisUpdate_.contains(a_stack->stackID)) {
				return false;
			}
		}
		if (a_pacingKey != 0 && !objectsUsedThisUpdate_.insert(a_pacingKey).second) {
			return false;
		}
		if (queuesConsoleCmd) {
			consoleFenceStacks_[a_stack->stackID] = 0;
			hasConsoleFencedStacks_.store(true, std::memory_order_release);
			objectsUsedThisUpdate_.insert(GetStackPacingKey(a_stack));
		} else if (queuesDeferredWork) {
			deferredFenceStacksThisUpdate_.insert(a_stack->stackID);
			hasDeferredFencedStacks_.store(true, std::memory_order_release);
			objectsUsedThisUpdate_.insert(GetStackPacingKey(a_stack));
		}
		return true;
	}

	void OpenPapyrusVM::MarkStackServedThisUpdate(const Stack* a_stack)
	{
		// A script the update thread starts or resumes continues on a worker as vanilla's continues in the tasklets
		// after the message phase: its next call that waits for a frame belongs to the next Update.
		if (!a_stack) {
			return;
		}
		std::lock_guard lk(pacingLock_);
		objectsUsedThisUpdate_.insert(GetStackPacingKey(a_stack));
	}

	void OpenPapyrusVM::BeginPacingUpdate()
	{
		std::lock_guard lk(pacingLock_);
		objectsUsedThisUpdate_.clear();
		deferredFenceStacksThisUpdate_.clear();
		hasDeferredFencedStacks_.store(false, std::memory_order_release);
		if (!consoleFenceStacks_.empty()) {
			if (!Addresses::HasPendingConsoleCommands()) {
				consoleFenceStacks_.clear();
			} else {
				constexpr std::uint32_t kMaxConsoleFenceUpdates = 600;
				for (auto it = consoleFenceStacks_.begin(); it != consoleFenceStacks_.end();) {
					if (++(it->second) >= kMaxConsoleFenceUpdates) {
						it = consoleFenceStacks_.erase(it);
					} else {
						++it;
					}
				}
			}
			hasConsoleFencedStacks_.store(!consoleFenceStacks_.empty(), std::memory_order_release);
		}
	}

	float OpenPapyrusVM::ProcessNextUpdateStacks(float a_budgetMS)
	{
		auto stacks = suspendedStackManager_.TakeNextUpdateStacks();
		if (stacks.empty()) {
			return 0.0f;
		}

		const auto budgetUs = static_cast<std::int64_t>(a_budgetMS * 1000.0f);
		const auto startTime = std::chrono::steady_clock::now();

		std::size_t next = 0;
		while (next < stacks.size()) {
			// Always serve the oldest call so a busy frame cannot starve it.
			if (next > 0 && !vm_->overstressed &&
				std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - startTime).count() > budgetUs) {
				break;
			}
			AttemptStackResume(stacks[next], false);
			++next;
		}

		if (next < stacks.size()) {
			suspendedStackManager_.ReturnNextUpdateStacks(stacks, next);
		}
		if (diagEnabled_) {
			diag_.heldRun.fetch_add(next, std::memory_order_relaxed);
		}
		return std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - startTime).count();
	}

	void OpenPapyrusVM::ProcessResumeQueue(float a_budgetMS, float a_thawBudgetMS, std::uint32_t& a_outSuspendedStacksCount)
	{
		const auto totalBudgetUs = static_cast<std::int64_t>(a_budgetMS * 1000.0f);
		const auto thawBudgetUs = static_cast<std::int64_t>(a_thawBudgetMS * 1000.0f);
		auto       startTime = std::chrono::steady_clock::now();
		const auto elapsedUs = [&startTime]() {
			return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - startTime).count();
		};

		// Thaw frozen stacks within budget (caller holds frozenStacksLock).
		auto&                  frozenHead = VMLayout::FrozenStacksHead(vm_);
		auto&                  frozenCount = VMLayout::FrozenStacksCount(vm_);
		auto                   currentStack = frozenHead;
		BSTSmartPointer<Stack> lastFrozenStack{};
		if (elapsedUs() <= thawBudgetUs) {
			while (currentStack) {
				if (!Addresses::VMAttemptStackThaw(vm_, currentStack.get())) {
					lastFrozenStack = currentStack;
					currentStack = currentStack->nextStack;
				} else {
					const auto nextStack = currentStack->nextStack;
					if (!lastFrozenStack) {
						frozenHead = nextStack;
					} else {
						lastFrozenStack->nextStack = nextStack;
					}
					currentStack->nextStack.reset();
					currentStack = nextStack;
					if (frozenCount > 0) {
						frozenCount -= 1;
					}
				}
				if (elapsedUs() > thawBudgetUs) {
					break;
				}
			}
		}
		// The thaw has its own share; the rest of the phase keeps the resume share.
		startTime = std::chrono::steady_clock::now();

		// Drain pendingLatentReturns queued while the VM was frozen (Fallout 4 specific; caller holds frozenStacksLock).
		// Always release via RE::free (game MemoryManager), never plugin CRT operator delete.
		auto& pendingLatent = VMLayout::PendingLatentReturns(vm_);
		while (!pendingLatent.empty() && (vm_->overstressed || elapsedUs() <= totalBudgetUs)) {
			auto* raw = pendingLatent.back().release();
			pendingLatent.pop_back();
			if (raw) {
				vm_->ReturnFromLatent(raw->stackID, raw->returnValue);
				raw->~PendingLatentReturn();
				RE::free(raw);
			}
		}

		SuspendedStack suspendedStack{};
		bool           continueProcessing = vm_->overstressed || elapsedUs() <= totalBudgetUs;

		auto& toSuspend = VMLayout::StacksToSuspend(vm_);
		auto& toSuspendOverflow = VMLayout::StacksToSuspendOverflow(vm_);
		auto& toResume = VMLayout::StacksToResume(vm_);
		auto& toResumeOverflow = VMLayout::StacksToResumeOverflow(vm_);

		{
			BSAutoLock guard(VMLayout::SuspendQueueLock(vm_));

			a_outSuspendedStacksCount =
				toSuspendOverflow->size() +
				EstimateVanillaQueueCount(toSuspend) +
				EstimateVanillaQueueCount(toResume) +
				toResumeOverflow->size() +
				suspendedStackManager_.GetCurrentSuspendedStackCount();

			std::swap(toSuspend, toResume);
			std::swap(toSuspendOverflow, toResumeOverflow);

			if (continueProcessing) {
				continueProcessing = Addresses::VMPopNextStackToResume(vm_, suspendedStack);
			}
		}

		while (continueProcessing) {
			AttemptStackResume(suspendedStack, false);

			BSAutoLock guard(VMLayout::SuspendQueueLock(vm_));
			if (!vm_->overstressed || EstimateVanillaQueueCount(toResume) == 0) {
				continueProcessing = elapsedUs() <= totalBudgetUs;
			} else {
				startTime = std::chrono::steady_clock::now();
			}
			if (continueProcessing) {
				continueProcessing = Addresses::VMPopNextStackToResume(vm_, suspendedStack);
			}
		}

		// Catch-all sweep for parked stacks (latent completions, external resets, memory and initializer waits).
		suspendedStackManager_.Update(false, (std::max)(0.0f, static_cast<float>(totalBudgetUs - elapsedUs()) / 1000.0f),
			vm_->overstressed);
	}

	void OpenPapyrusVM::ProcessMessageQueue(
		float          a_budgetMS,
		std::uint32_t& a_outRunningStacksCount,
		std::uint32_t& a_outFunctionMsgCount)
	{
		// A budget that is zero, negative or not a number (another plugin's hook, a starved frame) still runs one round,
		// as vanilla's message phase always runs its first message before it looks at the clock.
		const float budgetMS = a_budgetMS > 0.0f ? (std::min)(a_budgetMS, 10000.0f) : 0.0f;
		const auto  totalBudgetUs = static_cast<std::int64_t>(budgetMS * 1000.0f);
		const auto  startTime = std::chrono::steady_clock::now();

		{
			BSAutoLock guard(VMLayout::RunningStacksLock(vm_));
			a_outRunningStacksCount = VMLayout::AllRunningStacks(vm_).size();
		}
		{
			BSAutoLock guard(vm_->funcQueueLock);
			a_outFunctionMsgCount = vm_->uiWaitingFunctionMessages;
		}
		// Scripts started during the previous Update begin now, ahead of this Update's messages.
		RunDeferredStarts();
		taskletManager_.FlushWakes();

		OpenUpdateWindow();
		const util::scope_exit closeWindow{ [this]() noexcept { CloseUpdateWindow(); } };

		std::int64_t    elapsed = 0;
		FunctionMessage message{};
		const auto      deadline = startTime + std::chrono::microseconds(totalBudgetUs);
		for (bool firstRound = true; firstRound || elapsed < totalBudgetUs; firstRound = false) {
			// Calls prepared on workers first, then one queued message, until both are empty or the budget is spent.
			const bool ranPrepared = suspendedStackManager_.HasPreparedCalls() && ProcessPreparedCalls(deadline) != 0;
			const bool ranMessage = RunNextFunctionMessage(message);
			if (!ranMessage && !ranPrepared) {
				break;
			}
			if (ranMessage) {
				// Opportunistically serve any worker native hand-over that arrived while draining funcQueue.
				ServePendingUpdateRequests();
			}
			taskletManager_.FlushWakes();

			elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
				std::chrono::steady_clock::now() - startTime).count();
		}
		taskletManager_.FlushWakes();
	}

	bool OpenPapyrusVM::RunNextFunctionMessage(FunctionMessage& a_message)
	{
		const auto popStart = diagEnabled_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
		{
			BSAutoLock guard(vm_->funcQueueLock);
			if (!Addresses::VMPopNextFunctionMessage(vm_, a_message)) {
				return false;
			}
		}
		if (diagEnabled_) {
			diag_.popNs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now() - popStart).count()), std::memory_order_relaxed);
			diag_.pops.fetch_add(1, std::memory_order_relaxed);
		}

		// A script started during this Update (another script's CallFunctionNoWait, an event the frame sent) waits for
		// the next one: in vanilla its start is queued by a tasklet after the message phase, so the phase never sees it.
		if (a_message.type == FunctionMessage::Type::kCall && a_message.stack && a_message.stack->frames == 0 &&
			a_message.stack->stackID - firstStackIDThisUpdate_ < 0x80000000u) {
			std::lock_guard lk(deferredLock_);
			deferredStarts_.push_back(std::move(a_message));
			return true;
		}
		RunFunctionMessage(a_message);
		return true;
	}

	void OpenPapyrusVM::RunDeferredStarts()
	{
		std::vector<FunctionMessage> starts;
		{
			std::lock_guard lk(deferredLock_);
			starts.swap(deferredStarts_);
		}
		for (auto& start : starts) {
			RunFunctionMessage(start);
		}
	}

	void OpenPapyrusVM::RequeueDeferredStarts()
	{
		std::lock_guard lk(deferredLock_);
		for (auto& start : deferredStarts_) {
			Addresses::VMQueueFunctionCall(vm_, start.stack.get(), start.funcQuery);
		}
		deferredStarts_.clear();
	}

	void OpenPapyrusVM::RunFunctionMessage(FunctionMessage& a_message)
	{
		if (diagEnabled_) {
			diag_.messagesRun.fetch_add(1, std::memory_order_relaxed);
		}
		const auto messageStart = diagEnabled_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
		switch (a_message.type) {
		case FunctionMessage::Type::kCall:
			AttemptFunctionCall(a_message.stack.get(), a_message.funcQuery, false);
			if (diagEnabled_) {
				diag_.messageCallNs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
					std::chrono::steady_clock::now() - messageStart).count()), std::memory_order_relaxed);
				diag_.messageCalls.fetch_add(1, std::memory_order_relaxed);
			}
			break;
		case FunctionMessage::Type::kReturn:
			MarkStackServedThisUpdate(a_message.stack.get());
			AttemptFunctionReturn(a_message.stack.get(), true, false);
			if (diagEnabled_) {
				diag_.messageReturnNs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
					std::chrono::steady_clock::now() - messageStart).count()), std::memory_order_relaxed);
				diag_.messageReturns.fetch_add(1, std::memory_order_relaxed);
			}
			break;
		default:
			BSScriptUtil::PostVMMessage(vm_, ErrorLogger::Severity::kError, "Internal Error: Unknown function message");
			break;
		}
	}

	void OpenPapyrusVM::ServePendingUpdateRequests()
	{
		if (auto* pending = updateRequests_.load(std::memory_order_acquire);
			pending != nullptr && pending != UpdateWindow::Closed()) {
			auto* list = updateRequests_.exchange(nullptr, std::memory_order_acq_rel);
			if (list == UpdateWindow::Closed()) {
				updateRequests_.store(UpdateWindow::Closed(), std::memory_order_release);
			} else if (list != nullptr) {
				ServeUpdateRequests(list);
			}
		}
	}

	std::size_t OpenPapyrusVM::ProcessPreparedCalls(std::chrono::steady_clock::time_point a_deadline)
	{
		auto calls = suspendedStackManager_.TakePreparedCalls();
		if (calls.empty()) {
			return 0;
		}

		std::size_t next = 0;
		for (; next < calls.size(); ++next) {
			const auto callStart = std::chrono::steady_clock::now();
			if (next > 0 && callStart >= a_deadline) {
				break;
			}
			AttemptStackResume(calls[next].entry, false, calls[next].call.get());
			if (diagEnabled_) {
				diag_.preparedNs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
					std::chrono::steady_clock::now() - callStart).count()), std::memory_order_relaxed);
			}
			ServePendingUpdateRequests();
		}

		suspendedStackManager_.ReturnPreparedCalls(calls, next);
		if (diagEnabled_) {
			diag_.preparedRun.fetch_add(next, std::memory_order_relaxed);
		}
		return next;
	}

	void OpenPapyrusVM::OpenUpdateWindow()
	{
		updateRequests_.store(nullptr, std::memory_order_release);
	}

	bool OpenPapyrusVM::RunNativeOnUpdateThread(
		const BSTSmartPointer<Stack>&     a_stack,
		const BSTSmartPointer<IFunction>& a_function,
		std::uint64_t                     a_objectKey,
		IFunction::CallResult&            a_resultOut,
		bool&                             a_notRunOut)
	{
		UpdateWindow::Request request{ .stack = a_stack, .function = a_function.get(), .objectKey = a_objectKey };
		if (diagEnabled_) {
			request.queuedAt = std::chrono::steady_clock::now();
		}

		auto* head = updateRequests_.load(std::memory_order_relaxed);
		do {
			if (head == UpdateWindow::Closed()) {
				return false;
			}
			request.next = head;
		} while (!updateRequests_.compare_exchange_weak(
			head, &request, std::memory_order_acq_rel, std::memory_order_relaxed));

		bool done = false;
		for (std::uint32_t i = 0; i < UpdateWindow::kWorkerSpinPauses; ++i) {
			if (request.state.load(std::memory_order_acquire) == UpdateWindow::Request::kDone) {
				done = true;
				break;
			}
			_mm_pause();
		}

		if (!done) {
			std::uint32_t expected = UpdateWindow::Request::kPending;
			if (request.state.compare_exchange_strong(
					expected, UpdateWindow::Request::kSleeping, std::memory_order_acq_rel)) {
				while (request.state.load(std::memory_order_acquire) == UpdateWindow::Request::kSleeping) {
					request.state.wait(UpdateWindow::Request::kSleeping, std::memory_order_acquire);
				}
			}
		}

		a_resultOut = request.result;
		a_notRunOut = request.notRun;
		return true;
	}

	std::uint32_t OpenPapyrusVM::ServeUpdateRequests(UpdateWindow::Request* a_list)
	{
		// Reverse LIFO list to serve in arrival order.
		UpdateWindow::Request* ordered = nullptr;
		while (a_list != nullptr) {
			auto* const next = a_list->next;
			a_list->next = ordered;
			ordered = a_list;
			a_list = next;
		}

		std::uint32_t served = 0;
		while (ordered != nullptr) {
			auto* const request = ordered;
			ordered = request->next;

			if (TryClaimWindowTurnForCall(request->stack.get(), request->function, request->objectKey)) {
				if (diagEnabled_) {
					const auto waitUs = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
						std::chrono::steady_clock::now() - request->queuedAt).count());
					diag_.windowServed.fetch_add(1, std::memory_order_relaxed);
					diag_.windowWaitUs.fetch_add(waitUs, std::memory_order_relaxed);
					Diagnostics::Max(diag_.windowWaitMaxUs, waitUs);
				}
				if (diagEnabled_) {
					const auto t0 = std::chrono::steady_clock::now();
					request->result = CallNativeSerialized(request->function, request->stack, false);
					diag_.windowCallNs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
						std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
				} else {
					request->result = CallNativeSerialized(request->function, request->stack, false);
				}
			} else {
				request->result = IFunction::CallResult::kFailedRetry;
				request->notRun = true;
				if (diagEnabled_) {
					diag_.windowNotRun.fetch_add(1, std::memory_order_relaxed);
				}
			}

			if (request->state.exchange(UpdateWindow::Request::kDone, std::memory_order_acq_rel) ==
				UpdateWindow::Request::kSleeping) {
				request->state.notify_one();
			}
			++served;
		}
		return served;
	}

	void OpenPapyrusVM::CloseUpdateWindow()
	{
		auto* request = updateRequests_.exchange(UpdateWindow::Closed(), std::memory_order_acq_rel);
		if (request == UpdateWindow::Closed()) {
			return;
		}

		while (request != nullptr) {
			auto* const next = request->next;
			request->result = IFunction::CallResult::kFailedRetry;
			request->notRun = true;
			if (diagEnabled_) {
				diag_.windowNotRun.fetch_add(1, std::memory_order_relaxed);
			}
			if (request->state.exchange(UpdateWindow::Request::kDone, std::memory_order_acq_rel) ==
				UpdateWindow::Request::kSleeping) {
				request->state.notify_one();
			}
			request = next;
		}
	}

	void OpenPapyrusVM::ProcessUpdateWindow(float a_updateBudgetMS, std::chrono::steady_clock::time_point a_updateStart)
	{
		using Clock = std::chrono::steady_clock;

		const auto   windowStart = Clock::now();
		const double remainingUs =
			static_cast<double>(a_updateBudgetMS) * 1000.0 -
			std::chrono::duration<double, std::micro>(windowStart - a_updateStart).count();
		if (remainingUs <= 0.0) {
			return;
		}

		const auto deadline =
			windowStart + std::chrono::microseconds(
							  static_cast<std::int64_t>(remainingUs * UpdateWindow::kRemainingBudgetFraction));

		auto            lastServed = windowStart;
		std::uint32_t   pauses = UpdateWindow::kMinPauses;
		FunctionMessage message{};

		while (Clock::now() < deadline && IsUpdateWindowOpen()) {
			auto* head = updateRequests_.load(std::memory_order_acquire);
			if (head == UpdateWindow::Closed()) {
				break;
			}
			if (head != nullptr) {
				auto* list = updateRequests_.exchange(nullptr, std::memory_order_acq_rel);
				if (list == UpdateWindow::Closed()) {
					// Another thread closed the window; restore Closed sentinel and exit.
					updateRequests_.store(UpdateWindow::Closed(), std::memory_order_release);
					break;
				}
				ServeUpdateRequests(list);
				lastServed = Clock::now();
				pauses = UpdateWindow::kMinPauses;
				continue;
			}

			// Nothing handed over: calls prepared on workers and queued messages use the time instead of waiting for
			// it, as they do in the paused game's loop. When the game leaves the VM little of its budget, this is
			// where most waiting calls run.
			const bool ranPrepared = suspendedStackManager_.HasPreparedCalls() && ProcessPreparedCalls(deadline) != 0;
			const bool ranMessage = !ranPrepared && RunNextFunctionMessage(message);
			if (ranPrepared || ranMessage) {
				taskletManager_.FlushWakes();
				lastServed = Clock::now();
				pauses = UpdateWindow::kMinPauses;
				continue;
			}
			taskletManager_.FlushWakes();

			if (std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - lastServed).count() >=
				UpdateWindow::kMaxIdleMicroseconds) {
				break;
			}

			for (std::uint32_t i = 0; i < pauses; ++i) {
				if (updateRequests_.load(std::memory_order_relaxed) != nullptr) {
					break;
				}
				_mm_pause();
			}
			pauses = (std::min)(pauses * 2u, UpdateWindow::kMaxPauses);
		}
	}

	void OpenPapyrusVM::ReportDiagnostics()
	{
		const auto PerCallUs = [](std::uint64_t a_ns, std::uint64_t a_count) {
			return a_count ? static_cast<double>(a_ns) / 1000.0 / static_cast<double>(a_count) : 0.0;
		};
		const auto updates = Diagnostics::Take(diag_.updates);
		const auto perUpdateMs = [updates](std::uint64_t a_us) {
			return updates ? static_cast<double>(a_us) / 1000.0 / static_cast<double>(updates) : 0.0;
		};
		const auto updateMs = perUpdateMs(Diagnostics::Take(diag_.updateUs));
		const auto heldMs = perUpdateMs(Diagnostics::Take(diag_.heldUs));
		const auto resumeMs = perUpdateMs(Diagnostics::Take(diag_.resumeUs));
		const auto messageMs = perUpdateMs(Diagnostics::Take(diag_.messageUs));
		const auto served = Diagnostics::Take(diag_.windowServed);
		const auto waitUs = Diagnostics::Take(diag_.windowWaitUs);
		const auto waitMaxUs = Diagnostics::Take(diag_.windowWaitMaxUs);
		const auto stepCalls = Diagnostics::Take(diag_.stepCalls);
		const auto preparedRun = Diagnostics::Take(diag_.preparedRun);

		std::size_t runningStacks = 0;
		{
			BSAutoLock guard(VMLayout::RunningStacksLock(vm_));
			runningStacks = VMLayout::AllRunningStacks(vm_).size();
		}
		std::uint32_t waitingMessages = 0;
		{
			BSAutoLock guard(vm_->funcQueueLock);
			waitingMessages = vm_->uiWaitingFunctionMessages;
		}
		std::uint32_t frozenStacks = 0;
		{
			BSAutoLock guard(VMLayout::FrozenStacksLock(vm_));
			frozenStacks = VMLayout::FrozenStacksCount(vm_);
		}
		const auto [nextUpdateStacks, otherStacks] = suspendedStackManager_.GetNextUpdateAndOtherCounts();

		logger::info(
			"[Diagnostics] {} updates, {:.2f} ms each (held calls {:.2f}, resume {:.2f}, messages and window {:.2f}), "
			"tasklet phase {:.2f} ms; "
			"natives inline in tasklet phase {}, served in window {} (wait avg {:.2f} ms, max {:.2f} ms), not run in window {}, "
			"queued as messages {}, messages run {}, held calls run {}; parked next update {}, parked other {}; "
			"now: running stacks {}, waiting messages {}, next-update list {}, other list {}, frozen {}, "
			"worker queue {}, overstressed {}; per call (us): message call {:.1f} (native {:.1f}), message return {:.1f}, "
			"window native {:.1f}; tasklet phase: TasksToJobs {}, jobs added {}, runs {}, ended for lack of work {}, "
			"parked for it {}, resumed in it {}, run by Update instead {}; update-thread native call steps (us) over {} calls: "
			"call info {:.2f}, lock {:.2f}, lookup {:.2f}, pacing and argument check {:.2f}, frame {:.2f}, return {:.2f}, message pop {:.2f}; "
			"prepared on workers {}, run {} ({:.2f} us each), waiting {}"sv,
			updates, updateMs, heldMs, resumeMs, messageMs, perUpdateMs(Diagnostics::Take(diag_.taskletPhaseUs)),
			Diagnostics::Take(diag_.inlineNatives), served,
			served ? static_cast<double>(waitUs) / 1000.0 / static_cast<double>(served) : 0.0,
			static_cast<double>(waitMaxUs) / 1000.0, Diagnostics::Take(diag_.windowNotRun),
			Diagnostics::Take(diag_.toMessageQueue), Diagnostics::Take(diag_.messagesRun), Diagnostics::Take(diag_.heldRun),
			Diagnostics::Take(diag_.parkedNextUpdate), Diagnostics::Take(diag_.parkedOther),
			runningStacks, waitingMessages, nextUpdateStacks, otherStacks, frozenStacks,
			taskletManager_.GetQueueLength(), vm_->overstressed,
			PerCallUs(Diagnostics::Take(diag_.messageCallNs), Diagnostics::Take(diag_.messageCalls)),
			PerCallUs(Diagnostics::Take(diag_.nativeCallNs), Diagnostics::Take(diag_.nativeCalls)),
			PerCallUs(Diagnostics::Take(diag_.messageReturnNs), Diagnostics::Take(diag_.messageReturns)),
			PerCallUs(Diagnostics::Take(diag_.windowCallNs), served),
			Diagnostics::Take(diag_.tasksToJobsCalls), Diagnostics::Take(diag_.phaseJobsAdded), Diagnostics::Take(diag_.phaseRuns),
			Diagnostics::Take(diag_.phaseEndedNoWork), Diagnostics::Take(diag_.parkedTaskletPhase),
			Diagnostics::Take(diag_.phaseResumed), Diagnostics::Take(diag_.phaseFallbackResumed),
			stepCalls,
			PerCallUs(Diagnostics::Take(diag_.stepQueryNs), stepCalls), PerCallUs(Diagnostics::Take(diag_.stepLockNs), stepCalls),
			PerCallUs(Diagnostics::Take(diag_.stepLookupNs), stepCalls), PerCallUs(Diagnostics::Take(diag_.stepCheckNs), stepCalls),
			PerCallUs(Diagnostics::Take(diag_.stepFrameNs), stepCalls), PerCallUs(Diagnostics::Take(diag_.stepReturnNs), stepCalls),
			PerCallUs(Diagnostics::Take(diag_.popNs), Diagnostics::Take(diag_.pops)),
			Diagnostics::Take(diag_.preparedHeld), preparedRun, PerCallUs(Diagnostics::Take(diag_.preparedNs), preparedRun),
			suspendedStackManager_.GetPreparedCallCount());
	}
}
