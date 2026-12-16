// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#include "OpenPapyrusVM.h"

#include "Addresses.h"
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

		std::uint32_t EstimateVanillaQueueCount(const BSTCommonStaticMessageQueue_SuspendedStack_128* a_queue) noexcept
		{
			return VMLayout::StaticQueueCount(a_queue);
		}
	}

	OpenPapyrusVM::OpenPapyrusVM(VirtualMachine* a_vm) :
		vm_(a_vm),
		taskletManager_(),
		suspendedStackManager_(this)
	{
		logger::info("OpenPapyrusVM attached to VirtualMachine @ 0x{:X}"sv, reinterpret_cast<std::uintptr_t>(a_vm));
	}

	OpenPapyrusVM::~OpenPapyrusVM()
	{
		CloseUpdateWindow();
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
		// Budget shifted toward function messages & update window because event-based suspension
		// eliminates almost all per-frame polling in ProcessResumeQueue.
		constexpr float kMessageBudgetFrac = 0.55f;
		constexpr float kNextUpdateBudgetFrac = 0.10f;
		constexpr float kResetBudgetFrac = 0.047f;
		constexpr float kResumeBudgetFrac = 0.15f;
		constexpr float kArrayCleanupBudgetFrac = 0.039f;
		constexpr float kStructCleanupBudgetFrac = 0.04f;
		constexpr float kUnneededObjCleanupBudgetFrac = 0.029f;
		constexpr float kObjectCleanupBudgetFrac = 0.04f;

		const float messageBudget = kMessageBudgetFrac * a_budgetMS;
		const float nextUpdateBudget = kNextUpdateBudgetFrac * a_budgetMS;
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

				// Calls moved here from the previous Update run first, so each is the first call on its object.
				BeginPacingUpdate();
				ProcessNextUpdateStacks(nextUpdateBudget);

				Addresses::VMProcessResetQueue(vm_, resetBudget);
				ProcessResumeQueue(resumeBudget, event.suspendedStacksCount);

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

				ProcessMessageQueue(messageBudget, a_budgetMS, updateStart, event.runningStacksCount, event.functionMsgCount);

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
	}

	OpenPapyrusVM::FunctionCallStatus OpenPapyrusVM::AttemptFunctionCall(
		Stack*                                 a_stack,
		const BSTSmartPointer<IFuncCallQuery>& a_query,
		bool                                   a_callingFromTasklets)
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

		// 1. Query function call info
		if (!a_query || !a_query->GetFunctionCallInfo(callType, objectTypeInfo, fnName, functionSelf, args)) {
			BSScriptUtil::PostStackError(vm_, heldStack.get(), ErrorLogger::Severity::kError,
				"Unable to obtain function call information - returning None");
			return failCall();
		}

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

		// Notify parked waiters for any object whose lock becomes free on exit from this call.
		const util::scope_exit notifyFreeObjects{ [&]() noexcept {
			if (suspendedStackManager_.GetCurrentSuspendedStackCount() == 0) {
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

		// 5. Exchange object lock from caller's self to callee's self
		if (!BSScriptUtil::ExchangeObjectLock(heldStack.get(), topSelfObj.get(), functionSelfObj.get())) {
			if (!a_callingFromTasklets) {
				Addresses::StackSetState(heldStack.get(), Stack::State::kWaitingInOtherStackForCall, bindInterface);
				SuspendStack(heldStack, a_query, { .reason = SuspendReason::kObjectFree, .object = functionSelfObj });
			} else {
				Addresses::VMQueueFunctionCall(vm_, heldStack.get(), a_query);
			}
			return FunctionCallStatus::kStalled;
		}

		const auto releaseTakenLock = [&]() {
			if (functionSelfObj != nullptr && functionSelfObj != topSelfObj) {
				Addresses::ObjectUnlockForRunning(functionSelfObj.get(), heldStack.get());
			}
		};

		const auto abortCall = [&]() -> FunctionCallStatus {
			releaseTakenLock();
			return failCall();
		};

		// 6. Resolve target function
		BSTSmartPointer<ObjectTypeInfo> targetTypeInfo{};
		BSTSmartPointer<IFunction>      function{};

		switch (callType) {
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

		// 7. Natives never run on decoupled tasklet worker threads (safety guarantee for game & F4SE plugin natives).
		//    Script functions remain runnable on workers; natives run on the Update thread (either inline during Update
		//    or handed over via the Update window).
		const bool          functionCallableFromTasklets = function->CanBeCalledFromTasklets() && !function->GetIsNative();
		const bool          handOverToUpdateThread = a_callingFromTasklets && !functionCallableFromTasklets && IsUpdateWindowOpen();
		const std::uint64_t pacingKey = GetPacingKey(function.get(), functionSelfObj.get());

		const auto parkUntilNextUpdate = [&]() -> FunctionCallStatus {
			releaseTakenLock();
			Addresses::StackSetState(heldStack.get(), Stack::State::kRetryCall, bindInterface);
			SuspendStack(heldStack, a_query, { .reason = SuspendReason::kNextUpdate });
			return FunctionCallStatus::kStalled;
		};

		// A call run inline on the update thread claims its object here; a handed-over call claims it when served.
		if (!a_callingFromTasklets && !TryClaimObjectForUpdate(pacingKey)) {
			return parkUntilNextUpdate();
		}

		// Keep polling readers a frame apart so scripts polling after starting an async transition do not see stale state.
		if (handOverToUpdateThread && BSScriptUtil::IsUsedForPolling(function.get())) {
			releaseTakenLock();
			Addresses::StackSetState(heldStack.get(), Stack::State::kRetryCall, bindInterface);
			SuspendStack(heldStack, a_query, { .reason = SuspendReason::kOther });
			return FunctionCallStatus::kStalled;
		}

		if (!a_callingFromTasklets || functionCallableFromTasklets || handOverToUpdateThread) {
			if (!BSScriptUtil::ValidateSignatureAndFixupNones(function, args, vm_, heldStack.get())) {
				return abortCall();
			}

			const auto pushStatus = Addresses::StackPushFrame(heldStack.get(), function, objectTypeInfo, functionSelf, args);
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
				} else {
					callResult = function->Call(heldStack, *vm_->errorLogger, *vm_, a_callingFromTasklets);
				}

				switch (callResult) {
				case IFunction::CallResult::kCompleted:
					return AttemptFunctionReturn(heldStack.get(), true, a_callingFromTasklets) ?
					           FunctionCallStatus::kComplete :
					           FunctionCallStatus::kStalled;

				case IFunction::CallResult::kSetupForVM:
					return FunctionCallStatus::kRunning;

				case IFunction::CallResult::kInProgress:
					return FunctionCallStatus::kStalled;

				case IFunction::CallResult::kFailedRetry:
					Addresses::StackPopFrame(heldStack.get());
					releaseTakenLock();
					Addresses::StackSetState(heldStack.get(), Stack::State::kRetryCall, bindInterface);
					SuspendStack(heldStack, a_query, { .reason = SuspendReason::kOther });
					return FunctionCallStatus::kStalled;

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

		releaseTakenLock();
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
			if (suspendedStackManager_.GetCurrentSuspendedStackCount() == 0) {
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
		suspendedStackManager_.SuspendStack(entry, a_details);
	}

	void OpenPapyrusVM::AttemptStackResume(SuspendedStack& a_suspendedStack, bool a_callingFromTasklets)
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
			switch (AttemptFunctionCall(heldStack.get(), a_suspendedStack.funcCallQuery, a_callingFromTasklets)) {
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
		taskletManager_.ClearAllTasks();
		suspendedStackManager_.ExtractAllSuspendedStacks();
	}

	std::uint64_t OpenPapyrusVM::GetPacingKey(const IFunction* a_function, const Object* a_self) const
	{
		// Only member natives the game would queue for the next frame; tasklet-callable natives run at once in vanilla too.
		if (!a_function || !a_self || !a_function->GetIsNative() || a_function->CanBeCalledFromTasklets()) {
			return 0;
		}

		// Key by handle: a form can carry several script objects (its native type and each attached script).
		const auto handle = a_self->GetHandle();
		const auto emptyHandle = vm_->handlePolicy ? vm_->handlePolicy->EmptyHandle() : 0;
		if (handle != 0 && handle != emptyHandle) {
			return handle;
		}
		return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(a_self)) | (std::uint64_t{ 1 } << 63);
	}

	bool OpenPapyrusVM::TryClaimObjectForUpdate(std::uint64_t a_key)
	{
		if (a_key == 0) {
			return true;
		}
		std::lock_guard lk(pacingLock_);
		return objectsUsedThisUpdate_.insert(a_key).second;
	}

	void OpenPapyrusVM::BeginPacingUpdate()
	{
		std::lock_guard lk(pacingLock_);
		objectsUsedThisUpdate_.clear();
	}

	void OpenPapyrusVM::ProcessNextUpdateStacks(float a_budgetMS)
	{
		auto stacks = suspendedStackManager_.TakeNextUpdateStacks();
		if (stacks.empty()) {
			return;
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
	}

	void OpenPapyrusVM::ProcessResumeQueue(float a_budgetMS, std::uint32_t& a_outSuspendedStacksCount)
	{
		const auto totalBudgetUs = static_cast<std::int64_t>(a_budgetMS * 1000.0f);
		auto       startTime = std::chrono::steady_clock::now();
		const auto elapsedUs = [&startTime]() {
			return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - startTime).count();
		};

		// Thaw frozen stacks within budget (caller holds frozenStacksLock).
		auto&                  frozenHead = VMLayout::FrozenStacksHead(vm_);
		auto&                  frozenCount = VMLayout::FrozenStacksCount(vm_);
		auto                   currentStack = frozenHead;
		BSTSmartPointer<Stack> lastFrozenStack{};
		if (elapsedUs() <= totalBudgetUs) {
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
				if (elapsedUs() > totalBudgetUs) {
					break;
				}
			}
		}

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

		// Catch-all sweep for parked stacks (latent completions, external resets, polling readers).
		suspendedStackManager_.Update(false);
	}

	void OpenPapyrusVM::ProcessMessageQueue(
		float                                 a_budgetMS,
		float                                 a_updateBudgetMS,
		std::chrono::steady_clock::time_point a_updateStart,
		std::uint32_t&                        a_outRunningStacksCount,
		std::uint32_t&                        a_outFunctionMsgCount)
	{
		const auto totalBudgetUs = static_cast<std::int64_t>(a_budgetMS * 1000.0f);
		const auto startTime = std::chrono::steady_clock::now();

		{
			BSAutoLock guard(VMLayout::RunningStacksLock(vm_));
			a_outRunningStacksCount = VMLayout::AllRunningStacks(vm_).size();
		}
		{
			BSAutoLock guard(vm_->funcQueueLock);
			a_outFunctionMsgCount = vm_->uiWaitingFunctionMessages;
		}

		OpenUpdateWindow();
		const util::scope_exit closeWindow{ [this]() noexcept { CloseUpdateWindow(); } };

		std::int64_t    elapsed = 0;
		FunctionMessage message{};
		while (elapsed < totalBudgetUs) {
			bool popped = false;
			{
				BSAutoLock guard(vm_->funcQueueLock);
				popped = Addresses::VMPopNextFunctionMessage(vm_, message);
			}
			if (!popped) {
				break;
			}

			switch (message.type) {
			case FunctionMessage::Type::kCall:
				AttemptFunctionCall(message.stack.get(), message.funcQuery, false);
				break;
			case FunctionMessage::Type::kReturn:
				AttemptFunctionReturn(message.stack.get(), true, false);
				break;
			default:
				BSScriptUtil::PostVMMessage(vm_, ErrorLogger::Severity::kError, "Internal Error: Unknown function message");
				break;
			}

			// Opportunistically serve any worker native hand-over that arrived while draining funcQueue.
			if (auto* pending = updateRequests_.load(std::memory_order_acquire);
				pending != nullptr && pending != UpdateWindow::Closed()) {
				auto* list = updateRequests_.exchange(nullptr, std::memory_order_acq_rel);
				if (list == UpdateWindow::Closed()) {
					updateRequests_.store(UpdateWindow::Closed(), std::memory_order_release);
				} else if (list != nullptr) {
					ServeUpdateRequests(list);
				}
			}

			elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
				std::chrono::steady_clock::now() - startTime).count();
		}

		// Serve natives handed over from decoupled workers for the remainder of the Update budget.
		ProcessUpdateWindow(a_updateBudgetMS, a_updateStart);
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

			if (TryClaimObjectForUpdate(request->objectKey)) {
				request->result = request->function->Call(request->stack, *vm_->errorLogger, *vm_, false);
			} else {
				request->result = IFunction::CallResult::kFailedRetry;
				request->notRun = true;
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

		auto          lastServed = windowStart;
		std::uint32_t pauses = UpdateWindow::kMinPauses;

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
}
