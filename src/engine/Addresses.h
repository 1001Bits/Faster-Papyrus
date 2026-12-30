// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "Runtime.h"

namespace Engine::Addresses
{
	// Every ID below is verified against OG 1.10.163, VR 1.2.72, NG 1.10.984, AE 1.11.221 and AE 1.11.240 binaries.

	// GameVM::GameVM -> calls BSScript::CreateVirtualMachine
	inline constexpr REL::RelocationID GameVMCtor{ 35833, 2251292 };
	inline constexpr std::ptrdiff_t    GameVMCreateVMCallOffsetOG = 0x51A;
	inline constexpr std::ptrdiff_t    GameVMCreateVMCallOffsetNG = 0x73B;

	// GameVM::ProcessEvent(const BSScript::StatsEvent&, ...) — overstress & automatic stack-dump trigger
	inline constexpr REL::RelocationID GameVM_ProcessStatsEvent{ 857394, 2251364 };

	// BSJobs::JobList::AddJob(JobList*, void (*)(void*), void*, std::uint64_t); VR 1.2.72 maps the OG ID.
	inline constexpr REL::RelocationID JobList_AddJob{ 546314, 2268875 };

	// BSScript::CreateVirtualMachine
	inline constexpr REL::RelocationID CreateVirtualMachine{ 424587, 2314605 };

	// BSScript::Internal::VirtualMachine internal methods
	inline constexpr REL::RelocationID VM_SaveGame{ 1357293, 2315192 };
	inline constexpr std::ptrdiff_t    VM_SaveGameVROffset = 0x2708460;  // VR 1.2.72 (not in VR Address Library CSV)
	inline constexpr REL::RelocationID VM_GetProperty{ 1201966, 2315222 };
	inline constexpr REL::RelocationID VM_GetMethod{ 549268, 2315224 };
	inline constexpr REL::RelocationID VM_QueueFunctionCall{ 1039670, 2315226 };
	inline constexpr REL::RelocationID VM_QueueReturn{ 1185086, 2315227 };
	inline constexpr REL::RelocationID VM_StartScriptExecution{ 370149, 2315230 };
	inline constexpr REL::RelocationID VM_AttemptFunctionCall{ 1500402, 2315231 };
	inline constexpr REL::RelocationID VM_AttemptFunctionReturn{ 4306, 2315232 };
	inline constexpr REL::RelocationID VM_ProcessResetQueue{ 188657, 2315236 };
	inline constexpr REL::RelocationID VM_ProcessMessageQueue{ 412932, 2315237 };
	inline constexpr REL::RelocationID VM_ProcessResumeQueue{ 464818, 2315238 };
	inline constexpr REL::RelocationID VM_ProcessArrayCleanup{ 780305, 2315239 };
	inline constexpr REL::RelocationID VM_ProcessStructCleanup{ 155003, 2315240 };
	inline constexpr REL::RelocationID VM_ProcessObjectCleanup{ 1111819, 2315241 };
	inline constexpr REL::RelocationID VM_ProcessUnneededObjectCleanup{ 925208, 2315242 };
	inline constexpr REL::RelocationID VM_AttemptStackThaw{ 428326, 2315248 };
	inline constexpr REL::RelocationID VM_SuspendStack{ 1292242, 2315249 };
	inline constexpr REL::RelocationID VM_PopNextStackToResume{ 121235, 2315250 };
	inline constexpr REL::RelocationID VM_CreateStackAuto{ 107558, 2315251 };
	inline constexpr REL::RelocationID VM_CleanUpStack{ 38511, 2315254 };
	inline constexpr REL::RelocationID VM_CallOnInit{ 888703, 2315256 };
	inline constexpr REL::RelocationID VM_AllStacksFrozen{ 87721, 2315259 };
	inline constexpr REL::RelocationID VM_PopNextFunctionMessage{ 153591, 2315260 };
	inline constexpr REL::RelocationID VM_PushTask{ 497808, 2315569 };

	// BSScript::Object / Stack / Type helpers
	inline constexpr REL::RelocationID Object_TryLockForRunning{ 1578197, 2314440 };
	inline constexpr REL::RelocationID Object_UnlockForRunning{ 1311966, 2314441 };
	inline constexpr REL::RelocationID ObjectTypeInfo_GetStaticFunction{ 1442352, 2314530 };
	inline constexpr REL::RelocationID PropertyTypeInfo_GetGetFunction{ 796559, 2315611 };
	inline constexpr REL::RelocationID PropertyTypeInfo_GetSetFunction{ 1393798, 2315612 };
	inline constexpr REL::RelocationID VM_ValidateSignatureAndFixupNones{ 713830, 2315603 };
	inline constexpr REL::RelocationID Stack_PopFrame{ 872902, 2314677 };
	inline constexpr REL::RelocationID Stack_PushFrame{ 845514, 2314678 };
	inline constexpr REL::RelocationID Stack_SetState{ 738806, 2314679 };

	// BSScript::Internal::CodeTasklet
	inline constexpr REL::RelocationID CodeTasklet_Process{ 614585, 2315660 };
	inline constexpr REL::RelocationID CodeTasklet_ReturnFromFunction{ 891214, 2315661 };
	inline constexpr REL::RelocationID CodeTasklet_HandleArrayCreate{ 1337567, 2315689 };
	inline constexpr REL::RelocationID CodeTasklet_HandleArrayAddElements{ 1553607, 2315695 };
	inline constexpr REL::RelocationID CodeTasklet_HandleArrayInsertElement{ 1311834, 2315696 };

	// BSScript::LinkerProcessor
	inline constexpr REL::RelocationID LinkerProcessor_ConvertVariableType{ 1067614, 2316087 };

	// BSScript::Internal::ReadableStringTable::StringTableScrapPage::ReadStringIntoBuffer
	inline constexpr REL::RelocationID ReadableStringTable_ReadStringIntoBuffer{ 1442270, 2314798 };

	// Deferred console command queue count (BSTArray::size drained by Console::DrainCommandQueue in Main::Update)
	inline constexpr REL::RelocationID Console_CommandQueueSize{ 828640, 2701398 };

	inline bool HasPendingConsoleCommands() noexcept
	{
		static REL::Relocation<const volatile std::uint32_t*> count{ Console_CommandQueueSize };
		const auto* ptr = count.get();
		return ptr != nullptr && *ptr != 0;
	}

	// Typed native callers into Fallout 4's VM & BSScript types
	inline bool ObjectTryLockForRunning(RE::BSScript::Object* a_obj, RE::BSScript::Stack* a_stack)
	{
		using func_t = bool (*)(RE::BSScript::Object*, RE::BSScript::Stack*);
		static REL::Relocation<func_t> func{ Object_TryLockForRunning };
		return func(a_obj, a_stack);
	}

	inline void ObjectUnlockForRunning(RE::BSScript::Object* a_obj, RE::BSScript::Stack* a_stack)
	{
		using func_t = void (*)(RE::BSScript::Object*, RE::BSScript::Stack*);
		static REL::Relocation<func_t> func{ Object_UnlockForRunning };
		func(a_obj, a_stack);
	}

	inline void StackPopFrame(RE::BSScript::Stack* a_stack)
	{
		using func_t = void (*)(RE::BSScript::Stack*);
		static REL::Relocation<func_t> func{ Stack_PopFrame };
		func(a_stack);
	}

	inline RE::BSScript::IMemoryPagePolicy::AllocationStatus StackPushFrame(
		RE::BSScript::Stack*                                    a_stack,
		const RE::BSTSmartPointer<RE::BSScript::IFunction>&     a_func,
		const RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_objType,
		const RE::BSScript::Variable&                           a_self,
		const RE::BSScrapArray<RE::BSScript::Variable>&         a_args)
	{
		using func_t = RE::BSScript::IMemoryPagePolicy::AllocationStatus (*)(
			RE::BSScript::Stack*,
			const RE::BSTSmartPointer<RE::BSScript::IFunction>&,
			const RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo>&,
			const RE::BSScript::Variable&,
			const RE::BSScrapArray<RE::BSScript::Variable>&);
		static REL::Relocation<func_t> func{ Stack_PushFrame };
		return func(a_stack, a_func, a_objType, a_self, a_args);
	}

	inline void StackSetState(
		RE::BSScript::Stack*                    a_stack,
		RE::BSScript::Stack::State              a_state,
		RE::BSScript::IVMObjectBindInterface*   a_bindInterface)
	{
		using func_t = void (*)(RE::BSScript::Stack*, RE::BSScript::Stack::State, RE::BSScript::IVMObjectBindInterface*);
		static REL::Relocation<func_t> func{ Stack_SetState };
		func(a_stack, a_state, a_bindInterface);
	}

	inline bool VMGetProperty(
		RE::BSScript::Internal::VirtualMachine*                 a_vm,
		const RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_objType,
		const char*                                             a_propName,
		RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo>&      a_outOwnerType,
		RE::BSScript::PropertyTypeInfo&                         a_outPropInfo)
	{
		using func_t = bool (*)(
			RE::BSScript::Internal::VirtualMachine*,
			const RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo>&,
			const char*,
			RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo>&,
			RE::BSScript::PropertyTypeInfo&);
		static REL::Relocation<func_t> func{ VM_GetProperty };
		return func(a_vm, a_objType, a_propName, a_outOwnerType, a_outPropInfo);
	}

	// Verified from OG AttemptFunctionCall (+0x6EE..+0x704): r8 = fnName, r9 = stateName!
	inline bool VMGetMethod(
		RE::BSScript::Internal::VirtualMachine*                 a_vm,
		const RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_objType,
		const RE::BSFixedString&                                a_funcName,
		const RE::BSFixedString&                                a_stateName,
		RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo>&      a_outOwnerType,
		RE::BSTSmartPointer<RE::BSScript::IFunction>&           a_outFunc)
	{
		using func_t = bool (*)(
			RE::BSScript::Internal::VirtualMachine*,
			const RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo>&,
			const RE::BSFixedString&,
			const RE::BSFixedString&,
			RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo>&,
			RE::BSTSmartPointer<RE::BSScript::IFunction>&);
		static REL::Relocation<func_t> func{ VM_GetMethod };
		return func(a_vm, a_objType, a_funcName, a_stateName, a_outOwnerType, a_outFunc);
	}

	// Verified from OG AttemptFunctionCall (+0x646..+0x64E): 4th arg bool a_searchParents = true!
	inline bool ObjectTypeInfoGetStaticFunction(
		const RE::BSScript::ObjectTypeInfo*            a_objType,
		const RE::BSFixedString&                       a_funcName,
		RE::BSTSmartPointer<RE::BSScript::IFunction>&  a_outFunc,
		bool                                           a_searchParents = true)
	{
		using func_t = bool (*)(
			const RE::BSScript::ObjectTypeInfo*,
			const RE::BSFixedString&,
			RE::BSTSmartPointer<RE::BSScript::IFunction>&,
			bool);
		static REL::Relocation<func_t> func{ ObjectTypeInfo_GetStaticFunction };
		return func(a_objType, a_funcName, a_outFunc, a_searchParents);
	}

	inline bool ValidateSignatureAndFixupNonesNative(
		const RE::BSTSmartPointer<RE::BSScript::IFunction>& a_func,
		RE::BSScrapArray<RE::BSScript::Variable>&           a_args,
		char*                                               a_errBuf,
		std::uint32_t                                       a_errBufSize)
	{
		using func_t = bool (*)(
			const RE::BSTSmartPointer<RE::BSScript::IFunction>&,
			RE::BSScrapArray<RE::BSScript::Variable>&,
			char*,
			std::uint32_t);
		static REL::Relocation<func_t> func{ VM_ValidateSignatureAndFixupNones };
		return func(a_func, a_args, a_errBuf, a_errBufSize);
	}

	inline void PropertyGetGetFunction(
		const RE::BSScript::PropertyTypeInfo*          a_propInfo,
		RE::BSTSmartPointer<RE::BSScript::IFunction>&  a_outFunc)
	{
		using func_t = void (*)(
			const RE::BSScript::PropertyTypeInfo*,
			RE::BSTSmartPointer<RE::BSScript::IFunction>&);
		static REL::Relocation<func_t> func{ PropertyTypeInfo_GetGetFunction };
		func(a_propInfo, a_outFunc);
	}

	inline void PropertyGetSetFunction(
		const RE::BSScript::PropertyTypeInfo*          a_propInfo,
		RE::BSTSmartPointer<RE::BSScript::IFunction>&  a_outFunc)
	{
		using func_t = void (*)(
			const RE::BSScript::PropertyTypeInfo*,
			RE::BSTSmartPointer<RE::BSScript::IFunction>&);
		static REL::Relocation<func_t> func{ PropertyTypeInfo_GetSetFunction };
		func(a_propInfo, a_outFunc);
	}

	inline bool VMQueueFunctionCall(
		RE::BSScript::Internal::VirtualMachine*                            a_vm,
		RE::BSScript::Stack*                                               a_stack,
		const RE::BSTSmartPointer<RE::BSScript::Internal::IFuncCallQuery>& a_query)
	{
		using func_t = bool (*)(
			RE::BSScript::Internal::VirtualMachine*,
			RE::BSScript::Stack*,
			const RE::BSTSmartPointer<RE::BSScript::Internal::IFuncCallQuery>&);
		static REL::Relocation<func_t> func{ VM_QueueFunctionCall };
		return func(a_vm, a_stack, a_query);
	}

	inline void VMQueueReturn(RE::BSScript::Internal::VirtualMachine* a_vm, RE::BSScript::Stack* a_stack)
	{
		using func_t = void (*)(RE::BSScript::Internal::VirtualMachine*, RE::BSScript::Stack*);
		static REL::Relocation<func_t> func{ VM_QueueReturn };
		func(a_vm, a_stack);
	}

	inline bool VMStartScriptExecution(RE::BSScript::Internal::VirtualMachine* a_vm, RE::BSScript::Stack* a_stack)
	{
		using func_t = bool (*)(RE::BSScript::Internal::VirtualMachine*, RE::BSScript::Stack*);
		static REL::Relocation<func_t> func{ VM_StartScriptExecution };
		return func(a_vm, a_stack);
	}

	inline void VMProcessResetQueue(RE::BSScript::Internal::VirtualMachine* a_vm, float a_budgetMS)
	{
		using func_t = void (*)(RE::BSScript::Internal::VirtualMachine*, float);
		static REL::Relocation<func_t> func{ VM_ProcessResetQueue };
		func(a_vm, a_budgetMS);
	}

	inline void VMProcessUnneededObjectCleanup(RE::BSScript::Internal::VirtualMachine* a_vm, float a_budgetMS)
	{
		using func_t = void (*)(RE::BSScript::Internal::VirtualMachine*, float);
		static REL::Relocation<func_t> func{ VM_ProcessUnneededObjectCleanup };
		func(a_vm, a_budgetMS);
	}

	inline bool VMAttemptStackThaw(RE::BSScript::Internal::VirtualMachine* a_vm, RE::BSScript::Stack* a_stack)
	{
		using func_t = bool (*)(RE::BSScript::Internal::VirtualMachine*, RE::BSScript::Stack*);
		static REL::Relocation<func_t> func{ VM_AttemptStackThaw };
		return func(a_vm, a_stack);
	}

	inline bool VMPopNextStackToResume(
		RE::BSScript::Internal::VirtualMachine*       a_vm,
		RE::BSScript::Internal::SuspendedStack&       a_outStack)
	{
		using func_t = bool (*)(RE::BSScript::Internal::VirtualMachine*, RE::BSScript::Internal::SuspendedStack&);
		static REL::Relocation<func_t> func{ VM_PopNextStackToResume };
		return func(a_vm, a_outStack);
	}

	inline bool VMPopNextFunctionMessage(
		RE::BSScript::Internal::VirtualMachine*       a_vm,
		RE::BSScript::Internal::FunctionMessage&      a_outMsg)
	{
		using func_t = bool (*)(RE::BSScript::Internal::VirtualMachine*, RE::BSScript::Internal::FunctionMessage&);
		static REL::Relocation<func_t> func{ VM_PopNextFunctionMessage };
		return func(a_vm, a_outMsg);
	}

	inline void VMCleanUpStack(RE::BSScript::Internal::VirtualMachine* a_vm, RE::BSScript::Stack* a_stack)
	{
		using func_t = void (*)(RE::BSScript::Internal::VirtualMachine*, RE::BSScript::Stack*);
		static REL::Relocation<func_t> func{ VM_CleanUpStack };
		func(a_vm, a_stack);
	}

	inline void VMCallOnInit(
		RE::BSScript::Internal::VirtualMachine*       a_vm,
		const RE::BSTSmartPointer<RE::BSScript::Object>& a_obj)
	{
		using func_t = void (*)(RE::BSScript::Internal::VirtualMachine*, const RE::BSTSmartPointer<RE::BSScript::Object>&);
		static REL::Relocation<func_t> func{ VM_CallOnInit };
		func(a_vm, a_obj);
	}

	inline void VMCreateStackAuto(
		RE::BSScript::Internal::VirtualMachine*                       a_vm,
		RE::BSScript::Stack::StackType                                a_type,
		const RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>& a_callback,
		const RE::BSTSmartPointer<RE::BSScript::Object>&              a_objToUnbind,
		RE::BSTSmartPointer<RE::BSScript::Stack>&                     a_outStack)
	{
		using func_t = void (*)(
			RE::BSScript::Internal::VirtualMachine*,
			RE::BSScript::Stack::StackType,
			const RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>&,
			const RE::BSTSmartPointer<RE::BSScript::Object>&,
			RE::BSTSmartPointer<RE::BSScript::Stack>&);
		static REL::Relocation<func_t> func{ VM_CreateStackAuto };
		func(a_vm, a_type, a_callback, a_objToUnbind, a_outStack);
	}

	inline void CodeTaskletProcess(RE::BSScript::Internal::CodeTasklet* a_tasklet)
	{
		using func_t = void (*)(RE::BSScript::Internal::CodeTasklet*);
		static REL::Relocation<func_t> func{ CodeTasklet_Process };
		func(a_tasklet);
	}
}
