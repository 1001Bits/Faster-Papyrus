// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#include "Hooks.h"

#include "Config.h"
#include "Runtime.h"
#include "engine/Addresses.h"
#include "engine/BSScriptUtil.h"
#include "engine/OpenPapyrusVM.h"
#include "engine/VMLayout.h"
#include "engine/Stack/Memory/SlabMemoryPagePolicy.h"

#include <Windows.h>
#include <intrin.h>

namespace Hooks
{
	using namespace RE;
	using namespace RE::BSScript;
	using namespace RE::BSScript::Internal;
	using Engine::OpenPapyrusVM;
	using Engine::SlabMemoryPagePolicy;
	using Engine::TaskletExecutionGuard;
	using Engine::TaskletManager;

	namespace
	{
		// Larger 16,384-entry DelayFunctor pools replacing GameVM's 512-entry embedded pools
		// (256 KiB each, 1 MiB total) so bursty latent/delayed calls (RemoveItem, MoveTo, etc.) never drop.
		template <std::uint32_t N>
		struct LargeDelayFunctorPool
		{
			using ElemT = BSTFreeListElem<BSTSmartPointer<GameScript::DelayFunctor>>;
			static_assert(sizeof(ElemT) == 0x10);

			const void*   vtable{ nullptr };  // 00
			std::uint32_t lock{ 0 };          // 08
			std::uint32_t pad0C{ 0 };         // 0C
			ElemT*        free{ nullptr };    // 10
			ElemT         elems[N]{};         // 18

			void Initialize(const void* a_vtable) noexcept
			{
				vtable = a_vtable;
				lock = 0;
				std::memset(elems, 0, sizeof(elems));
				for (std::uint32_t i = 0; i + 1 < N; ++i) {
					elems[i].next = &elems[i + 1];
				}
				elems[N - 1].next = nullptr;
				free = &elems[0];
			}

			BSTFreeList<BSTSmartPointer<GameScript::DelayFunctor>>* AsFreeList() noexcept
			{
				return reinterpret_cast<BSTFreeList<BSTSmartPointer<GameScript::DelayFunctor>>*>(this);
			}
		};

		// Heap-allocated once so static-destruction order can never destroy pools before GameVM::~GameVM.
		LargeDelayFunctorPool<0x4000>* g_renderSafeFunctorPool1 = nullptr;
		LargeDelayFunctorPool<0x4000>* g_renderSafeFunctorPool2 = nullptr;
		LargeDelayFunctorPool<0x4000>* g_postRenderFunctorPool1 = nullptr;
		LargeDelayFunctorPool<0x4000>* g_postRenderFunctorPool2 = nullptr;

		void SwapGameVMDelayFunctorPools(GameVM* a_gameVM)
		{
			if (!a_gameVM) {
				return;
			}

			// Verified from GameVM::GameVM disassembly across OG/VR/NG/AE:
			// AE 1.11.240 shifted GameVM members after the policy block by +0x10 bytes.
			const std::ptrdiff_t aeShift = Runtime::IsAE() ? 0x10 : 0x0;
			auto* const          base = reinterpret_cast<std::byte*>(a_gameVM);

			using QueueT = BSTCommonLLMessageQueue<BSTSmartPointer<GameScript::DelayFunctor>>;
			auto* const rsQueue1 = reinterpret_cast<QueueT*>(base + 0x2638 + aeShift);
			auto* const rsQueue2 = reinterpret_cast<QueueT*>(base + 0x4678 + aeShift);
			auto* const prQueue1 = reinterpret_cast<QueueT*>(base + 0x66B8 + aeShift);
			auto* const prQueue2 = reinterpret_cast<QueueT*>(base + 0x86F8 + aeShift);

			if (!rsQueue1->freeList || !rsQueue2->freeList || !prQueue1->freeList || !prQueue2->freeList) {
				logger::warn("GameVM delay-functor freeLists unexpectedly null; skipping pool expansion"sv);
				return;
			}

			if (!g_renderSafeFunctorPool1) {
				g_renderSafeFunctorPool1 = new LargeDelayFunctorPool<0x4000>();
				g_renderSafeFunctorPool2 = new LargeDelayFunctorPool<0x4000>();
				g_postRenderFunctorPool1 = new LargeDelayFunctorPool<0x4000>();
				g_postRenderFunctorPool2 = new LargeDelayFunctorPool<0x4000>();
			}

			const auto* origVtable = *reinterpret_cast<const void* const*>(rsQueue1->freeList);
			g_renderSafeFunctorPool1->Initialize(origVtable);
			g_renderSafeFunctorPool2->Initialize(origVtable);
			g_postRenderFunctorPool1->Initialize(origVtable);
			g_postRenderFunctorPool2->Initialize(origVtable);

			// Swap the backing freeList pointer of each queue in place (preserves game vtable & locks).
			rsQueue1->freeList = g_renderSafeFunctorPool1->AsFreeList();
			rsQueue2->freeList = g_renderSafeFunctorPool2->AsFreeList();
			prQueue1->freeList = g_postRenderFunctorPool1->AsFreeList();
			prQueue2->freeList = g_postRenderFunctorPool2->AsFreeList();

			logger::info("Swapped GameVM delay-functor pools (512 -> 16384 entries each, AE shift=0x{:X})"sv, aeShift);
		}

		// Creates a clean 5-byte-prologue trampoline for functions whose first instruction is a
		// 5-byte non-RIP-relative stack store (`mov [rsp+disp8], reg`), then patches a 5-byte JMP at a_target.
		template <class FnPtr>
		FnPtr InstallFiveByteDetour(std::uintptr_t a_target, FnPtr a_hook, std::string_view a_name)
		{
			struct Trampoline : Xbyak::CodeGenerator
			{
				Trampoline(std::uintptr_t a_src)
				{
					const auto* bytes = reinterpret_cast<const std::uint8_t*>(a_src);
					for (int i = 0; i < 5; ++i) {
						db(bytes[i]);
					}
					jmp(ptr[rip]);
					dq(a_src + 5);
				}
			};

			auto& trampoline = F4SE::GetTrampoline();
			Trampoline code{ a_target };
			code.ready();
			auto* const origStub = trampoline.allocate(code);
			trampoline.write_branch<5>(a_target, reinterpret_cast<std::uintptr_t>(a_hook));
			logger::info("Installed detour {} @ 0x{:X}"sv, a_name, a_target);
			return reinterpret_cast<FnPtr>(origStub);
		}

		// =========================================================================
		// 1. GameVM::GameVM -> BSScript::CreateVirtualMachine hook
		// =========================================================================
		struct CreateVirtualMachineHook
		{
			static bool thunk(
				BSTSmartPointer<IVirtualMachine>& a_outVM,
				IVMSaveLoadInterface*&            a_outSaveLoad,
				IVMDebugInterface*&               a_outDebug,
				ErrorLogger&                      a_errorLogger,
				IMemoryPagePolicy&                a_memoryPagePolicy,
				IObjectHandlePolicy&              a_handlePolicy,
				ObjectBindPolicy&                 a_bindPolicy,
				IClientVM&                        a_clientVM,
				IStackCallbackSaveInterface&      a_callbackSave,
				IProfilePolicy*                   a_profilePolicy,
				ISavePatcherInterface&            a_savePatcher)
			{
				(void)a_memoryPagePolicy;
				logger::info("CreateVirtualMachine intercepted: installing SlabMemoryPagePolicy & OpenPapyrusVM"sv);

				// Swap GameVM's four 512-entry delay-functor pools to 16,384-entry pools.
				// GameVM inherits IClientVM at offset +0x00, and the pools are already constructed before this call.
				SwapGameVMDelayFunctorPools(reinterpret_cast<GameVM*>(&a_clientVM));

				auto& slabPolicy = SlabMemoryPagePolicy::GetSingleton();
				const bool ok = func(
					a_outVM,
					a_outSaveLoad,
					a_outDebug,
					a_errorLogger,
					slabPolicy,
					a_handlePolicy,
					a_bindPolicy,
					a_clientVM,
					a_callbackSave,
					a_profilePolicy,
					a_savePatcher);

				if (ok && a_outVM) {
					auto* const vm = static_cast<VirtualMachine*>(a_outVM.get());
					OpenPapyrusVM::Attach(vm);
				}
				return ok;
			}

			static inline REL::Relocation<decltype(thunk)> func;

			static void Install()
			{
				const std::ptrdiff_t callOffset =
					Runtime::IsNGOrAE() ? Engine::Addresses::GameVMCreateVMCallOffsetNG : Engine::Addresses::GameVMCreateVMCallOffsetOG;
				REL::Relocation<std::uintptr_t> target{ Engine::Addresses::GameVMCtor, callOffset };
				util::verify_call_instruction(target.address(), "GameVM::GameVM -> CreateVirtualMachine");
				func = F4SE::GetTrampoline().write_call<5>(target.address(), thunk);
				logger::info("Installed CreateVirtualMachineHook @ 0x{:X}"sv, target.address());
			}
		};

		// =========================================================================
		// 2. VirtualMachine VTable hooks (identical slot indices on OG/VR/NG/AE)
		// =========================================================================
		struct VMVTableHooks
		{
			using DtorFn = void* (*)(VirtualMachine*, std::uint32_t);
			using UpdateFn = void (*)(VirtualMachine*, float);
			using UpdateTaskletsFn = void (*)(VirtualMachine*, float);
			using TasksToJobsFn = void (*)(VirtualMachine*, RE::BSScript::JobList&);
			using ReloadTypeFn = bool (*)(VirtualMachine*, const char*);
			using SaveGameFn = bool (*)(IVMSaveLoadInterface*, BSStorage&, const IHandleReaderWriter&, bool);
			using LoadGameFn = bool (*)(IVMSaveLoadInterface*, const BSStorage&, const IHandleReaderWriter&, bool&, bool&);
			using CleanupLoadGameFn = void (*)(IVMSaveLoadInterface*);
			using DropAllFn = void (*)(IVMSaveLoadInterface*);
			using DumpStacksFn = void (*)(IVMDebugInterface*);

			static inline REL::Relocation<DtorFn>       origDtor;
			static inline REL::Relocation<UpdateFn>     origUpdate;
			static inline REL::Relocation<UpdateTaskletsFn> origUpdateTasklets;
			static inline REL::Relocation<TasksToJobsFn>    origTasksToJobs;
			static inline REL::Relocation<ReloadTypeFn> origReloadType;
			static inline REL::Relocation<SaveGameFn>   origSaveGame;
			static inline REL::Relocation<LoadGameFn>   origLoadGame;
			static inline REL::Relocation<CleanupLoadGameFn> origCleanupLoadGame;
			static inline REL::Relocation<DropAllFn>    origDropAllRunningData;
			static inline REL::Relocation<DumpStacksFn> origDumpRunningStacks;

			static void* Hook_Dtor(VirtualMachine* a_this, std::uint32_t a_flags)
			{
				if (auto* engine = OpenPapyrusVM::Get(); engine && engine->GetVM() == a_this) {
					OpenPapyrusVM::Detach();
				}
				return origDtor(a_this, a_flags);
			}

			// "Module.dll+0x1234" for a code address, so a log line can say which game or plugin code made a call.
			static std::string DescribeCodeAddress(const void* a_address)
			{
				HMODULE module = nullptr;
				if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
						static_cast<LPCWSTR>(a_address), &module) || !module) {
					return std::format("0x{:X}", reinterpret_cast<std::uintptr_t>(a_address));
				}
				wchar_t path[MAX_PATH]{};
				const auto length = GetModuleFileNameW(module, path, MAX_PATH);
				std::wstring_view name(path, length);
				if (const auto slash = name.find_last_of(L"\\/"); slash != std::wstring_view::npos) {
					name.remove_prefix(slash + 1);
				}
				std::string narrow;
				for (const wchar_t c : name) {
					narrow.push_back(c < 0x80 ? static_cast<char>(c) : '?');
				}
				return std::format("{}+0x{:X}", narrow, reinterpret_cast<std::uintptr_t>(a_address) - reinterpret_cast<std::uintptr_t>(module));
			}

			// The game hands the VM between 0.1 ms and its update / post-load budget (up to fPostLoadUpdateTimeMS);
			// anything outside [0.1, 10000] ms comes from code that changes script timing or an invalid register.
			// Faster Papyrus clamps it (see OpenPapyrusVM::Update), and names the caller in the log once, then at
			// most once a minute.
			static void NoteInvalidUpdateBudget(float a_budget, const void* a_caller)
			{
				static std::atomic<std::uint32_t> count{ 0 };
				static std::atomic<std::int64_t>  lastLogged{ 0 };
				const auto total = count.fetch_add(1, std::memory_order_relaxed) + 1;
				const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
				auto       last = lastLogged.load(std::memory_order_relaxed);
				if (total != 1 && now - last < 60) {
					return;
				}
				if (!lastLogged.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
					return;
				}
				const float clamped = a_budget > 10000.0f ? 10000.0f : 0.1f;
				logger::warn("The script update was given an invalid time budget ({} ms) by {} ({} time(s) so far); Faster "
							 "Papyrus clamps it to {} ms instead. Another plugin may be changing script timing."sv,
					a_budget, DescribeCodeAddress(a_caller), total, clamped);
			}

			static void Hook_Update(VirtualMachine* a_this, float a_budget)
			{
				if (auto* engine = OpenPapyrusVM::Get(); engine && engine->GetVM() == a_this) {
					if (!(a_budget >= 0.1f && a_budget <= 10000.0f)) {
						NoteInvalidUpdateBudget(a_budget, _ReturnAddress());
					}
					engine->Update(a_budget);
					return;
				}
				origUpdate(a_this, a_budget);
			}

			static void Hook_UpdateTasklets(VirtualMachine* a_this, float a_budget)
			{
				origUpdateTasklets(a_this, a_budget);
				if (auto* engine = OpenPapyrusVM::Get(); engine && engine->GetVM() == a_this) {
					engine->UpdateTasklets(a_budget);
				}
			}

			static void Hook_TasksToJobs(VirtualMachine* a_this, RE::BSScript::JobList& a_jobList)
			{
				origTasksToJobs(a_this, a_jobList);
				if (auto* engine = OpenPapyrusVM::Get(); engine && engine->GetVM() == a_this) {
					engine->AddTaskletPhaseJob(a_jobList);
				}
			}

			static bool Hook_ReloadType(VirtualMachine* a_this, const char* a_objectTypeName)
			{
				if (auto* engine = OpenPapyrusVM::Get(); engine && engine->GetVM() == a_this) {
					engine->CloseUpdateWindow();
					TaskletExecutionGuard guard(engine->GetTaskletManager());
					return origReloadType(a_this, a_objectTypeName);
				}
				return origReloadType(a_this, a_objectTypeName);
			}

			static bool Hook_SaveGame(IVMSaveLoadInterface* a_iface, BSStorage& a_storage, const IHandleReaderWriter& a_rw, bool a_flag)
			{
				if (auto* engine = OpenPapyrusVM::Get()) {
					const auto mainTid = engine->GetMainThreadID();
					const bool isOffMainThread = mainTid != 0 && GetCurrentThreadId() != mainTid;
					if (isOffMainThread) {
						const bool unsafeBgSave =
							GetModuleHandleW(L"FastSavingFallout.dll") != nullptr ||
							Engine::VMLayout::FreezeState(engine->GetVM()) != VirtualMachine::FreezeState::kFrozen ||
							engine->GetTaskletManager().HasWork();
						if (unsafeBgSave) {
							static std::atomic<bool> loggedOnce{ false };
							if (!loggedOnce.exchange(true, std::memory_order_relaxed)) {
								logger::info("Blocked background-thread VirtualMachine::SaveGame (e.g. FastSavingFallout AsyncVMSerializer); "
											 "falling back to synchronous main-thread save to preserve Papyrus state"sv);
							}
							return false;
						}
					}

					engine->CloseUpdateWindow();
					TaskletExecutionGuard guard(engine->GetTaskletManager());
					engine->PrepareForSave();
					return origSaveGame(a_iface, a_storage, a_rw, a_flag);
				}
				return origSaveGame(a_iface, a_storage, a_rw, a_flag);
			}

			static bool Hook_LoadGame(IVMSaveLoadInterface* a_iface, const BSStorage& a_storage, const IHandleReaderWriter& a_rw, bool& a_loadOk, bool& a_saveInvalid)
			{
				if (auto* engine = OpenPapyrusVM::Get()) {
					// Keep workers stopped across the entire save-load sequence until CleanupLoadGame (vt2[6])
					// clears the loaded string table and GameVM finishes loading delay functors and events.
					engine->BeginLoadGameBarrier();
					return origLoadGame(a_iface, a_storage, a_rw, a_loadOk, a_saveInvalid);
				}
				return origLoadGame(a_iface, a_storage, a_rw, a_loadOk, a_saveInvalid);
			}

			static void Hook_CleanupLoadGame(IVMSaveLoadInterface* a_iface)
			{
				if (auto* engine = OpenPapyrusVM::Get()) {
					engine->CloseUpdateWindow();
					TaskletExecutionGuard guard(engine->GetTaskletManager());
					origCleanupLoadGame(a_iface);
					engine->EndLoadGameBarrier();
					return;
				}
				origCleanupLoadGame(a_iface);
			}

			static void Hook_DropAllRunningData(IVMSaveLoadInterface* a_iface)
			{
				if (auto* engine = OpenPapyrusVM::Get()) {
					engine->CloseUpdateWindow();
					TaskletExecutionGuard guard(engine->GetTaskletManager());
					engine->OnDropAllRunningData();
					origDropAllRunningData(a_iface);
					engine->EndLoadGameBarrier();
					return;
				}
				origDropAllRunningData(a_iface);
			}

			static void Hook_DumpRunningStacksToLog(IVMDebugInterface* a_iface)
			{
				if (auto* engine = OpenPapyrusVM::Get()) {
					engine->CloseUpdateWindow();
					TaskletExecutionGuard guard(engine->GetTaskletManager());
					engine->PrepareForSave();
					origDumpRunningStacks(a_iface);
					return;
				}
				origDumpRunningStacks(a_iface);
			}

			static void Install()
			{
				REL::Relocation<std::uintptr_t> vt0{ VirtualMachine::VTABLE[0] };  // IVirtualMachine
				origDtor = vt0.write_vfunc(0x00, Hook_Dtor);
				origUpdate = vt0.write_vfunc(0x03, Hook_Update);
				origUpdateTasklets = vt0.write_vfunc(0x04, Hook_UpdateTasklets);
				origTasksToJobs = vt0.write_vfunc(0x11, Hook_TasksToJobs);
				origReloadType = vt0.write_vfunc(0x10, Hook_ReloadType);

				REL::Relocation<std::uintptr_t> vt2{ VirtualMachine::VTABLE[2] };  // IVMSaveLoadInterface
				// Detour VirtualMachine::SaveGame directly at the function entry rather than only patching VTABLE[2][0x01],
				// so plugins that load earlier and cache the original vtable pointer (such as FastSavingFallout) cannot
				// bypass our worker barrier and PrepareForSave() flush.
				const std::uintptr_t saveGameAddr = REL::Module::IsVR() ?
				                                        (REL::Module::get().base() + Engine::Addresses::VM_SaveGameVROffset) :
				                                        REL::Relocation<std::uintptr_t>{ Engine::Addresses::VM_SaveGame }.address();
				static constexpr std::uint8_t kSavePrologueOG[] = { 0x40, 0x53, 0x55, 0x41, 0x55 };        // push rbx; push rbp; push r13
				static constexpr std::uint8_t kSavePrologueNG[] = { 0x4C, 0x89, 0x44, 0x24, 0x18 };        // mov [rsp+0x18], r8
				const bool savePrologueOk = Runtime::IsNGOrAE() ?
				                                util::verify_bytes(saveGameAddr, kSavePrologueNG) :
				                                util::verify_bytes(saveGameAddr, kSavePrologueOG);
				if (savePrologueOk) {
					origSaveGame = reinterpret_cast<std::uintptr_t>(
						InstallFiveByteDetour<SaveGameFn>(saveGameAddr, &Hook_SaveGame, "VirtualMachine::SaveGame"));
				} else {
					logger::warn("VirtualMachine::SaveGame prologue mismatch @ 0x{:X}; falling back to VTable hook"sv, saveGameAddr);
					origSaveGame = vt2.write_vfunc(0x01, Hook_SaveGame);
				}
				origLoadGame = vt2.write_vfunc(0x02, Hook_LoadGame);
				origCleanupLoadGame = vt2.write_vfunc(0x06, Hook_CleanupLoadGame);
				origDropAllRunningData = vt2.write_vfunc(0x07, Hook_DropAllRunningData);

				REL::Relocation<std::uintptr_t> vt3{ VirtualMachine::VTABLE[3] };  // IVMDebugInterface
				origDumpRunningStacks = vt3.write_vfunc(0x01, Hook_DumpRunningStacksToLog);

				logger::info("Installed VirtualMachine VTable hooks (Update, UpdateTasklets, TasksToJobs, ReloadType, SaveGame, LoadGame, CleanupLoadGame, DropAllRunningData, DumpRunningStacksToLog)"sv);
			}
		};

		// =========================================================================
		// 3. VirtualMachine internal detours
		// =========================================================================
		struct VMInternalHooks
		{
			using PushTaskFn = void (*)(VirtualMachine*, CodeTasklet*);
			using QueueReturnFn = void (*)(VirtualMachine*, Stack*);
			using AttemptCallFn = OpenPapyrusVM::FunctionCallStatus (*)(VirtualMachine*, Stack*, const BSTSmartPointer<IFuncCallQuery>&, bool);
			using AttemptReturnFn = bool (*)(VirtualMachine*, Stack*, bool, bool);
			using AllFrozenFn = bool (*)(VirtualMachine*);
			using CreateStackAutoFn = void (*)(
				VirtualMachine*,
				Stack::StackType,
				const BSTSmartPointer<IStackCallbackFunctor>&,
				const BSTSmartPointer<Object>&,
				BSTSmartPointer<Stack>&);

			static inline PushTaskFn        origPushTask{ nullptr };
			static inline QueueReturnFn     origQueueReturn{ nullptr };
			static inline AttemptCallFn     origAttemptCall{ nullptr };
			static inline AttemptReturnFn   origAttemptReturn{ nullptr };
			static inline AllFrozenFn       origAllFrozen{ nullptr };
			static inline CreateStackAutoFn origCreateStackAuto{ nullptr };

			static void Hook_PushTask(VirtualMachine* a_vm, CodeTasklet* a_tasklet)
			{
				if (auto* engine = OpenPapyrusVM::Get(); engine && engine->GetVM() == a_vm) {
					engine->PushTask(a_tasklet);
					return;
				}
				origPushTask(a_vm, a_tasklet);
			}

			static void Hook_QueueReturn(VirtualMachine* a_vm, Stack* a_stack)
			{
				// Final return on worker optimization: when returning the last frame of a normal,
				// unfrozen stack with no callback and no object-to-unbind, finish directly on the worker
				// so the object lock is released and waiters wake immediately instead of next frame.
				if (auto* engine = OpenPapyrusVM::Get(); engine && engine->GetVM() == a_vm && a_stack) {
					if (TaskletManager::IsWorkerThread() &&
						a_stack->frames == 1 &&
						a_stack->stackType == Engine::BSScriptUtil::kStackTypeNormal &&
						a_stack->callback == nullptr &&
						a_stack->objToUnbind == nullptr &&
						a_stack->freezeState == Stack::FreezeState::kUnfrozen) {
						engine->AttemptFunctionReturn(a_stack, true, true);
						return;
					}
				}
				origQueueReturn(a_vm, a_stack);
			}

			static OpenPapyrusVM::FunctionCallStatus Hook_AttemptFunctionCall(
				VirtualMachine*                        a_vm,
				Stack*                                 a_stack,
				const BSTSmartPointer<IFuncCallQuery>& a_query,
				bool                                   a_callingFromTasklets)
			{
				if (auto* engine = OpenPapyrusVM::Get(); engine && engine->GetVM() == a_vm) {
					return engine->AttemptFunctionCall(a_stack, a_query, a_callingFromTasklets);
				}
				return origAttemptCall(a_vm, a_stack, a_query, a_callingFromTasklets);
			}

			static bool Hook_AttemptFunctionReturn(VirtualMachine* a_vm, Stack* a_stack, bool a_frameCompleted, bool a_callingFromTasklets)
			{
				if (auto* engine = OpenPapyrusVM::Get(); engine && engine->GetVM() == a_vm) {
					return engine->AttemptFunctionReturn(a_stack, a_frameCompleted, a_callingFromTasklets);
				}
				return origAttemptReturn(a_vm, a_stack, a_frameCompleted, a_callingFromTasklets);
			}

			static bool Hook_AllStacksFrozen(VirtualMachine* a_vm)
			{
				if (auto* engine = OpenPapyrusVM::Get(); engine && engine->GetVM() == a_vm) {
					return engine->AllStacksFrozen();
				}
				return origAllFrozen(a_vm);
			}

			static void Hook_CreateStackAuto(
				VirtualMachine*                               a_vm,
				Stack::StackType                              a_type,
				const BSTSmartPointer<IStackCallbackFunctor>& a_callback,
				const BSTSmartPointer<Object>&                a_objToUnbind,
				BSTSmartPointer<Stack>&                       a_outStack)
			{
				// Reserve stack ID 0 so PapyrusVM.ShallowClone can unambiguously return 0 to the clone
				// and the clone's non-zero stack ID to the parent stack.
				if (a_vm) {
					BSAutoLock guard(Engine::VMLayout::RunningStacksLock(a_vm));
					auto&      nextID = Engine::VMLayout::NextStackID(a_vm);
					if (nextID == 0) {
						nextID = 1;
					}
				}
				origCreateStackAuto(a_vm, a_type, a_callback, a_objToUnbind, a_outStack);
				if (a_vm) {
					BSAutoLock guard(Engine::VMLayout::RunningStacksLock(a_vm));
					auto&      nextID = Engine::VMLayout::NextStackID(a_vm);
					if (nextID == 0) {
						nextID = 1;
					}
				}
			}

			static void InstallNGInlinedPushTaskHook()
			{
				if (!Runtime::IsNGOrAE()) {
					return;
				}

				// On NG 1.10.984 and AE 1.11.240, CodeTasklet::Process inlines PushTask at +0x0A9B..+0x0B21:
				//   +0x0A8F: mov rsi, [r14+0x18]      (vm)
				//   +0x0A93: mov dword ptr [r14+0x28], 1 (resumeReason = kNotResumingNoIncrement)
				//   +0x0A9B: lea rbx, [rsi+0x240]     (48 8d 9e 40 02 00 00) -> replace with branch to Hook_PushTask(rsi, r14)
				//   +0x0B21: mov rcx, [rbp+0x158]; mov edx, 0x9c0; mov [rdx+rcx], edi; jmp epilogue
				const auto fnAddr = REL::Relocation<std::uintptr_t>{ Engine::Addresses::CodeTasklet_Process }.address();
				const auto patchSite = fnAddr + 0x0A9B;
				const auto resumeSite = fnAddr + 0x0B21;

				static constexpr std::uint8_t kExpected[] = { 0x48, 0x8D, 0x9E, 0x40, 0x02, 0x00, 0x00 };
				if (!util::verify_bytes(patchSite, kExpected)) {
					F4SE::stl::report_and_fail(std::format(
						"[OpenPapyrusF4] CodeTasklet::Process inlined PushTask signature mismatch @ 0x{:X}", patchSite));
				}

				struct InlinedPushStub : Xbyak::CodeGenerator
				{
					InlinedPushStub(std::uintptr_t a_pushFn, std::uintptr_t a_resume)
					{
						mov(rcx, rsi);  // VirtualMachine*
						mov(rdx, r14);  // CodeTasklet*
						mov(rax, a_pushFn);
						call(rax);
						mov(rax, a_resume);
						jmp(rax);
					}
				};

				auto&           trampoline = F4SE::GetTrampoline();
				InlinedPushStub code{ reinterpret_cast<std::uintptr_t>(&Hook_PushTask), resumeSite };
				code.ready();
				auto* const stub = trampoline.allocate(code);
				REL::safe_fill(patchSite, REL::NOP, 7);
				trampoline.write_branch<5>(patchSite, reinterpret_cast<std::uintptr_t>(stub));
				logger::info("Installed NG/AE CodeTasklet::Process inlined PushTask hook @ 0x{:X}"sv, patchSite);
			}

			static void Install()
			{
				origPushTask = InstallFiveByteDetour<PushTaskFn>(
					REL::Relocation<std::uintptr_t>{ Engine::Addresses::VM_PushTask }.address(),
					&Hook_PushTask,
					"VirtualMachine::PushTask");

				origQueueReturn = InstallFiveByteDetour<QueueReturnFn>(
					REL::Relocation<std::uintptr_t>{ Engine::Addresses::VM_QueueReturn }.address(),
					&Hook_QueueReturn,
					"VirtualMachine::QueueReturn");

				origAttemptCall = InstallFiveByteDetour<AttemptCallFn>(
					REL::Relocation<std::uintptr_t>{ Engine::Addresses::VM_AttemptFunctionCall }.address(),
					&Hook_AttemptFunctionCall,
					"VirtualMachine::AttemptFunctionCall");

				origAttemptReturn = InstallFiveByteDetour<AttemptReturnFn>(
					REL::Relocation<std::uintptr_t>{ Engine::Addresses::VM_AttemptFunctionReturn }.address(),
					&Hook_AttemptFunctionReturn,
					"VirtualMachine::AttemptFunctionReturn");

				origAllFrozen = InstallFiveByteDetour<AllFrozenFn>(
					REL::Relocation<std::uintptr_t>{ Engine::Addresses::VM_AllStacksFrozen }.address(),
					&Hook_AllStacksFrozen,
					"VirtualMachine::AllStacksFrozen");

				origCreateStackAuto = InstallFiveByteDetour<CreateStackAutoFn>(
					REL::Relocation<std::uintptr_t>{ Engine::Addresses::VM_CreateStackAuto }.address(),
					&Hook_CreateStackAuto,
					"VirtualMachine::CreateStack(auto)");

				InstallNGInlinedPushTaskHook();
			}
		};

		// =========================================================================
		// 3b. ReadableStringTable::StringTableScrapPage::ReadStringIntoBuffer guard
		// =========================================================================
		// WritableStringTable::Save writes Papyrus strings up to 65,535 bytes with a 16-bit length
		// prefix, while ReadableStringTable::Load packs strings into fixed 4,096-byte
		// StringTableScrapPage buffers without checking length < 4096. Any >= 4096-byte string
		// overflows buf[4096] directly over curPtr (+0x1000) and faults on the NUL terminator write
		// (Fallout4.exe+270E49A on OG 1.10.163). Also handles null pages if ScrapHeap is exhausted.
		struct ReadableStringTableGuard
		{
			struct StringTableScrapPage
			{
				char  buf[4096];  // 0x0000
				char* curPtr;     // 0x1000
				char* endPtr;     // 0x1008
			};
			static_assert(offsetof(StringTableScrapPage, curPtr) == 0x1000);
			static_assert(offsetof(StringTableScrapPage, endPtr) == 0x1008);

			struct StringEntry
			{
				const char*   originalData;     // 0x00
				BSFixedString convertedString;  // 0x08
			};
			static_assert(sizeof(StringEntry) == 0x10);

			using ReadStringFn = bool (*)(StringTableScrapPage*, const BSStorage&, std::uint32_t, StringEntry&);
			static inline ReadStringFn origReadString{ nullptr };

			static bool Hook_ReadStringIntoBuffer(
				StringTableScrapPage* a_page,
				const BSStorage&      a_storage,
				std::uint32_t         a_length,
				StringEntry&          a_outEntry)
			{
				const bool fitsInPage =
					a_page != nullptr &&
					a_page->curPtr >= a_page->buf &&
					a_page->endPtr == a_page->buf + sizeof(a_page->buf) &&
					a_page->curPtr <= a_page->endPtr &&
					(static_cast<std::size_t>(a_length) + 1) <= static_cast<std::size_t>(a_page->endPtr - a_page->curPtr);

				if (fitsInPage) {
					return origReadString(a_page, a_storage, a_length, a_outEntry);
				}

				std::string temp(a_length, '\0');
				using StorageReadFn = std::uint32_t (*)(const BSStorage*, std::size_t, void*);
				const auto* const   vtable = *reinterpret_cast<const std::uintptr_t* const*>(&a_storage);
				const auto          readFn = reinterpret_cast<StorageReadFn>(vtable[4]);
				const std::uint32_t err = readFn(&a_storage, a_length, temp.data());

				if (err == 0) {
					a_outEntry.convertedString = BSFixedString(temp.c_str());
					a_outEntry.originalData = a_outEntry.convertedString.c_str();

					static std::atomic<std::uint32_t> loggedCount{ 0 };
					if (loggedCount.fetch_add(1, std::memory_order_relaxed) < 5) {
						logger::warn(
							"Safely loaded {} Papyrus string ({} bytes) via heap fallback to prevent StringTableScrapPage crash"sv,
							a_page == nullptr ? "null-page"sv : "oversized"sv,
							a_length);
					}
					return true;
				}

				a_outEntry.originalData = nullptr;
				a_outEntry.convertedString = BSFixedString();
				return false;
			}

			static void Install()
			{
				const std::uintptr_t target =
					REL::Relocation<std::uintptr_t>{ Engine::Addresses::ReadableStringTable_ReadStringIntoBuffer }.address();
				static constexpr std::uint8_t kExpectedPrologue[] = { 0x48, 0x89, 0x5C, 0x24, 0x08 };  // mov [rsp+8], rbx
				if (!util::verify_bytes(target, kExpectedPrologue)) {
					logger::warn("StringTableScrapPage::ReadStringIntoBuffer prologue mismatch @ 0x{:X}; skipped"sv, target);
					return;
				}
				origReadString = InstallFiveByteDetour<ReadStringFn>(
					target, &Hook_ReadStringIntoBuffer, "StringTableScrapPage::ReadStringIntoBuffer");
			}
		};

		// =========================================================================
		// 4. Byte patches: Dynamic array size cap (128 -> 65,536) & Missing types
		// =========================================================================
		struct ArrayCapSite
		{
			std::string_view              name;
			REL::RelocationID             id;
			std::uintptr_t                ogOffset;
			std::uintptr_t                ngOffset;
			std::uintptr_t                immediateOffset;
			std::span<const std::uint8_t> expected;
		};

		// Fixed application order keyed on the site name, independent of table order.
		std::uint64_t ArrayCapSiteKey(std::string_view a_name) noexcept
		{
			std::uint64_t x = 0x1AF5FCFFull;
			for (const char c : a_name) {
				x = (x ^ static_cast<std::uint8_t>(c)) * 0x100000001B3ull;
			}
			x ^= x >> 29;
			return x ^ 0xE3839EA9ull;
		}

		void InstallDynamicArrayCapPatches()
		{
			constexpr std::uint32_t kNewArrayCap = 0x10000;  // 65,536 elements
			const bool              ng = Runtime::IsNGOrAE();

			static constexpr std::uint8_t kCreateExpected[] = { 0x81, 0xFB, 0x80, 0x00, 0x00, 0x00 };  // cmp ebx, 0x80
			static constexpr std::uint8_t kAddExpected[] = { 0x81, 0xF9, 0x80, 0x00, 0x00, 0x00 };     // cmp ecx, 0x80
			static constexpr std::uint8_t kInsertExpected[] = { 0x3D, 0x80, 0x00, 0x00, 0x00 };        // cmp eax, 0x80

			std::array<ArrayCapSite, 3> sites{ {
				{ "HandleArrayCreate"sv, Engine::Addresses::CodeTasklet_HandleArrayCreate, 0x186, 0x1BE, 2, kCreateExpected },
				{ "HandleArrayAddElements"sv, Engine::Addresses::CodeTasklet_HandleArrayAddElements, 0x234, 0x26D, 2, kAddExpected },
				{ "HandleArrayInsertElement"sv, Engine::Addresses::CodeTasklet_HandleArrayInsertElement, 0x279, 0x2B5, 1, kInsertExpected },
			} };
			std::ranges::sort(sites, {}, [](const ArrayCapSite& a_site) { return ArrayCapSiteKey(a_site.name); });

			for (const auto& site : sites) {
				const auto addr = REL::Relocation<std::uintptr_t>{ site.id }.address() + (ng ? site.ngOffset : site.ogOffset);
				if (util::verify_bytes(addr, site.expected)) {
					REL::safe_write(addr + site.immediateOffset, kNewArrayCap);
					logger::info("Patched {} cap (128 -> 65536) @ 0x{:X}"sv, site.name, addr);
				} else if (util::verify_bytes(addr, site.expected.first(site.immediateOffset))) {
					// Same compare instruction with another limit: another plugin (LL FourPlay's uMaxArraySize, for
					// example) already sets this cap and may change it at runtime, so it keeps control of it.
					std::uint32_t current = 0;
					std::memcpy(&current, reinterpret_cast<const void*>(addr + site.immediateOffset), sizeof(current));
					logger::info("{} cap already set to {} by another plugin; left unchanged"sv, site.name, current);
				} else {
					logger::warn("{} cap signature mismatch @ 0x{:X}; skipped"sv, site.name, addr);
				}
			}
		}

		void InstallMissingTypeReferencePatch()
		{
			const auto fnAddr = REL::Relocation<std::uintptr_t>{ Engine::Addresses::LinkerProcessor_ConvertVariableType }.address();

			if (Runtime::IsNGOrAE()) {
				// NG/AE: +0x3FE: je +0x19 (74 19) -> nop; nop (90 90)
				const auto                    addr = fnAddr + 0x3FE;
				static constexpr std::uint8_t kExpected[] = { 0x74, 0x19 };
				if (util::verify_bytes(addr, kExpected)) {
					REL::safe_fill(addr, REL::NOP, 2);
					logger::info("Patched LinkerProcessor::ConvertVariableType missing-type check (NG/AE) @ 0x{:X}"sv, addr);
				} else {
					logger::warn("ConvertVariableType (NG/AE) signature mismatch @ 0x{:X}; skipped"sv, addr);
				}
			} else {
				// OG/VR: +0x62A: jne +0x18 (75 18) -> jmp +0x18 (EB 18)
				const auto                    addr = fnAddr + 0x62A;
				static constexpr std::uint8_t kExpected[] = { 0x75, 0x18 };
				if (util::verify_bytes(addr, kExpected)) {
					const std::uint8_t jmpOpcode = 0xEB;
					REL::safe_write(addr, jmpOpcode);
					logger::info("Patched LinkerProcessor::ConvertVariableType missing-type check (OG/VR) @ 0x{:X}"sv, addr);
				} else {
					logger::warn("ConvertVariableType (OG/VR) signature mismatch @ 0x{:X}; skipped"sv, addr);
				}
			}
		}

		void InstallErrorSkipFormatPatch()
		{
			if (!Config::Get().errorSkipFormat) {
				logger::info("ErrorSkipFormat disabled in OpenPapyrusF4.ini; skipped"sv);
				return;
			}

			// GameScript::Logger::PostErrorImpl (VTable slot 1, identical across OG/VR/NG/AE) leaves a dead
			// release-build block at +0x5D (cmp edi, 2; jl +0x22) that calls a_errMsg->GetErrorMsg() for every
			// kError/kFatal and immediately discards the formatted BSFixedString, even when bEnableLogging=0.
			// Changing jl (0x7C) -> jmp (0xEB) at +0x60 skips that throwaway format while preserving Papyrus.0.log,
			// threadErrors counters, and LogEvent sink notifications.
			REL::Relocation<const std::uintptr_t*> loggerVTable{ GameScript::Logger::VTABLE[0] };
			const std::uintptr_t                   postErrorAddr = loggerVTable.get()[1];
			const std::uintptr_t                   checkSite = postErrorAddr + 0x5D;
			static constexpr std::uint8_t          kExpected[] = { 0x83, 0xFF, 0x02, 0x7C, 0x22 };

			if (util::verify_bytes(checkSite, kExpected)) {
				const std::uint8_t jmpOpcode = 0xEB;
				REL::safe_write(checkSite + 3, jmpOpcode);
				logger::info("Patched ErrorSkipFormat (GameScript::Logger::PostErrorImpl dead error format) @ 0x{:X}"sv, checkSite + 3);
			} else {
				logger::warn("ErrorSkipFormat signature mismatch @ 0x{:X}; skipped"sv, checkSite);
			}
		}

		void InstallNoStackDumpsPatch()
		{
			if (!Config::Get().noStackDumps) {
				logger::info("NoStackDumps disabled in OpenPapyrusF4.ini; skipped"sv);
				return;
			}

			// GameVM::ProcessEvent(const BSScript::StatsEvent&) triggers automatic overstress stack dumps
			// (freezing the game while writing all running stacks). Patching the shouldDumpStacks branch to
			// always jump past the dump block preserves VM overstress tracking and manual console DumpPapyrusStacks.
			const auto fnAddr = REL::Relocation<std::uintptr_t>{ Engine::Addresses::GameVM_ProcessStatsEvent }.address();

			if (Runtime::IsNGOrAE()) {
				// NG/AE: +0x1B9: cmp [rbp+0x38], r12b; je +0x1CC (44 38 65 38 0F 84 CC 01 00 00)
				const auto                    checkSite = fnAddr + 0x1B9;
				static constexpr std::uint8_t kExpected[] = { 0x44, 0x38, 0x65, 0x38, 0x0F, 0x84, 0xCC, 0x01, 0x00, 0x00 };
				if (util::verify_bytes(checkSite, kExpected)) {
					static constexpr std::uint8_t kPatch[] = { 0x90, 0xE9, 0xCC, 0x01, 0x00, 0x00 };
					REL::safe_write(checkSite + 4, kPatch, sizeof(kPatch));
					logger::info("Patched NoStackDumps (NG/AE GameVM::ProcessEvent(StatsEvent)) @ 0x{:X}"sv, checkSite + 4);
				} else {
					logger::warn("NoStackDumps (NG/AE) signature mismatch @ 0x{:X}; skipped"sv, checkSite);
				}
			} else {
				// OG/VR: +0x1E0: cmp byte ptr [rsp+0x70], 0; je +0xB7 (80 7C 24 70 00 0F 84 B7 00 00 00)
				const auto                    checkSite = fnAddr + 0x1E0;
				static constexpr std::uint8_t kExpected[] = { 0x80, 0x7C, 0x24, 0x70, 0x00, 0x0F, 0x84, 0xB7, 0x00, 0x00, 0x00 };
				if (util::verify_bytes(checkSite, kExpected)) {
					static constexpr std::uint8_t kPatch[] = { 0x90, 0xE9, 0xB7, 0x00, 0x00, 0x00 };
					REL::safe_write(checkSite + 5, kPatch, sizeof(kPatch));
					logger::info("Patched NoStackDumps (OG/VR GameVM::ProcessEvent(StatsEvent)) @ 0x{:X}"sv, checkSite + 5);
				} else {
					logger::warn("NoStackDumps (OG/VR) signature mismatch @ 0x{:X}; skipped"sv, checkSite);
				}
			}
		}
	}

	void Install()
	{
		CreateVirtualMachineHook::Install();
		VMVTableHooks::Install();
		VMInternalHooks::Install();
		ReadableStringTableGuard::Install();
		InstallDynamicArrayCapPatches();
		InstallMissingTypeReferencePatch();
		InstallErrorSkipFormatPatch();
		InstallNoStackDumpsPatch();
		logger::info("All OpenPapyrusF4 hooks and patches installed successfully"sv);
	}
}
