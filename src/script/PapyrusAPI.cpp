// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#include "PapyrusAPI.h"

#include "engine/Addresses.h"
#include "engine/BSScriptUtil.h"
#include "engine/OpenPapyrusVM.h"

namespace PapyrusAPI
{
	using namespace RE;
	using namespace RE::BSScript;
	using namespace RE::BSScript::Internal;

	namespace
	{
		inline constexpr std::int32_t kCurrentPapyrusAPI = 1;
		inline constexpr auto         kAllocSuccess = static_cast<IMemoryPagePolicy::AllocationStatus>(0);

		bool ForkStack(
			Engine::OpenPapyrusVM*        a_engine,
			BSTSmartPointer<Stack>&       a_currentStack,
			bool                          a_fullClone,
			BSTSmartPointer<Stack>&       a_outStack)
		{
			if (!a_engine || !a_currentStack) {
				return false;
			}

			// Minimum 2 frames (caller + PapyrusVM native call) required.
			if (a_currentStack->frames < 2 || !a_currentStack->top || !a_currentStack->top->previousFrame) {
				return false;
			}

			// Do not clone object/property initializer stacks or frozen stacks.
			if (a_currentStack->stackType != Engine::BSScriptUtil::kStackTypeNormal) {
				return false;
			}
			if (a_currentStack->freezeState == Stack::FreezeState::kFrozen) {
				return false;
			}

			auto* const vm = a_engine->GetVM();

			// 1. Collect frames to clone (top-down, then reversed when pushing).
			std::vector<StackFrame*> framesToClone;
			if (!a_fullClone) {
				framesToClone.push_back(a_currentStack->top);
				framesToClone.push_back(a_currentStack->top->previousFrame);
			} else {
				for (auto* frame = a_currentStack->top; frame != nullptr; frame = frame->previousFrame) {
					framesToClone.push_back(frame);
				}
			}

			// 2. Create child stack (stack ID 0 is reserved, so childStack->stackID is guaranteed non-zero).
			BSTSmartPointer<Stack>                 childStack{};
			BSTSmartPointer<IStackCallbackFunctor> emptyCallback{};
			BSTSmartPointer<Object>                emptyObjToUnbind{};
			Engine::Addresses::VMCreateStackAuto(
				vm, a_currentStack->stackType.get(), emptyCallback, emptyObjToUnbind, childStack);
			if (!childStack) {
				return false;
			}

			childStack->state = a_currentStack->state;
			childStack->freezeState = a_currentStack->freezeState;
			childStack->returnValue = a_currentStack->returnValue;
			childStack->stackType = a_currentStack->stackType;

			// 3. Re-create stack frames and copy all frame variables (params + locals).
			bool validStack = true;
			for (auto* frame : std::views::reverse(framesToClone)) {
				const auto paramCount = frame->owningFunction->GetParamCount();
				const auto srcPageHint = a_currentStack->GetPageForFrame(frame);

				BSScrapArray<Variable> params;
				params.reserve(paramCount);
				for (std::uint32_t i = 0; i < paramCount; ++i) {
					params.push_back(a_currentStack->GetStackFrameVariable(frame, i, srcPageHint));
				}

				const auto pushStatus = Engine::Addresses::StackPushFrame(
					childStack.get(), frame->owningFunction, frame->owningObjectType, frame->self, params);
				if (pushStatus != kAllocSuccess || !childStack->top) {
					validStack = false;
					break;
				}

				childStack->top->ip = frame->ip;
				childStack->top->instructionsValid = frame->instructionsValid;

				const auto dstPageHint = childStack->GetPageForFrame(childStack->top);
				for (std::uint32_t i = 0; i < frame->size; ++i) {
					childStack->GetStackFrameVariable(childStack->top, i, dstPageHint) =
						a_currentStack->GetStackFrameVariable(frame, i, srcPageHint);
				}
			}

			if (!validStack) {
				Engine::Addresses::VMCleanUpStack(vm, childStack.get());
				return false;
			}

			// 4. Create tasklet via IVMSaveLoadInterface::CreateEmptyTasklet (works across all runtimes).
			BSTSmartPointer<CodeTasklet> newTasklet{};
			if (!static_cast<IVMSaveLoadInterface*>(vm)->CreateEmptyTasklet(childStack.get(), newTasklet) || !newTasklet) {
				Engine::Addresses::VMCleanUpStack(vm, childStack.get());
				return false;
			}
			childStack->owningTasklet = newTasklet;

			// 5. Return 0 to the clone and schedule it on TaskletManager.
			childStack->returnValue = static_cast<std::int32_t>(0);
			if (a_engine->AttemptFunctionReturn(childStack.get(), true, true)) {
				newTasklet->resumeReason = CodeTasklet::ResumeReason::kFunctionReturn;
				a_engine->PushTask(newTasklet.get());
			}

			a_outStack = std::move(childStack);
			return true;
		}

		std::int32_t GetPapyrusVMVersion(std::monostate)
		{
			return kCurrentPapyrusAPI;
		}

		std::int32_t MyStackID(IVirtualMachine&, std::uint32_t a_stackID, std::monostate)
		{
			return static_cast<std::int32_t>(a_stackID);
		}

		std::int32_t ShallowClone(IVirtualMachine& a_vm, std::uint32_t a_stackID, std::monostate)
		{
			auto* const engine = Engine::OpenPapyrusVM::Get();
			if (!engine) {
				return -1;
			}

			auto* const            vm = static_cast<VirtualMachine*>(&a_vm);
			BSTSmartPointer<Stack> currentStack{};
			if (!static_cast<IVMSaveLoadInterface*>(vm)->GetStackByID(a_stackID, currentStack) || !currentStack) {
				return -1;
			}

			BSTSmartPointer<Stack> childStack{};
			if (!ForkStack(engine, currentStack, false, childStack) || !childStack) {
				return -1;
			}

			return static_cast<std::int32_t>(childStack->stackID);
		}
	}

	bool Register(IVirtualMachine* a_vm)
	{
		if (!a_vm) {
			logger::critical("PapyrusAPI::Register called with null IVirtualMachine"sv);
			return false;
		}

		a_vm->BindNativeMethod("PapyrusVM", "GetPapyrusVMVersion", GetPapyrusVMVersion, true);
		a_vm->BindNativeMethod("PapyrusVM", "MyStackID", MyStackID, true);
		a_vm->BindNativeMethod("PapyrusVM", "ShallowClone", ShallowClone, true);

		logger::info("Registered PapyrusVM native API (version {})"sv, kCurrentPapyrusAPI);
		return true;
	}
}
