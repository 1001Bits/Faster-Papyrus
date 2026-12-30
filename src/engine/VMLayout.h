// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace Engine::VMLayout
{
	using VM = RE::BSScript::Internal::VirtualMachine;
	using SuspendQueue = RE::BSTCommonStaticMessageQueue_SuspendedStack_128;

	// Verified via disassembly/Ghidra across OG 1.10.163, NG 1.10.984, AE 1.11.240, and VR 1.2.72:
	//   OG/NG/AE: sizeof(VirtualMachine) = 0xC080, suspendQueue1/2 size = 0x1D00 each
	//             (locklessQueue at +0x1C80, fetched at +0x1000, end at +0x1100).
	//   VR 1.2.72: sizeof(VirtualMachine) = 0xBC80, suspendQueue1/2 size = 0x1B00 each
	//             (locklessQueue at +0x1A80, fetched at +0x1000, end at +0x1080).
	// Every VirtualMachine member from overflowSuspendArray1 (+0xBD00 flat / +0xB900 VR) onward is shifted by -0x400 in VR.
	inline constexpr std::ptrdiff_t kVRPostQueueShift = -0x400;

	[[nodiscard]] inline std::ptrdiff_t PostQueueShift() noexcept
	{
		return REL::Module::IsVR() ? kVRPostQueueShift : 0;
	}

	template <class T>
	[[nodiscard]] inline T& MemberAt(VM* a_vm, std::size_t a_flatOffset) noexcept
	{
		auto* base = reinterpret_cast<std::byte*>(a_vm);
		return *reinterpret_cast<T*>(base + a_flatOffset + PostQueueShift());
	}

	template <class T>
	[[nodiscard]] inline const T& MemberAt(const VM* a_vm, std::size_t a_flatOffset) noexcept
	{
		const auto* base = reinterpret_cast<const std::byte*>(a_vm);
		return *reinterpret_cast<const T*>(base + a_flatOffset + PostQueueShift());
	}

	static_assert(offsetof(VM, suspendQueueLock) == 0xBD30);
	static_assert(offsetof(VM, stacksToResume) == 0xBD38);
	static_assert(offsetof(VM, stacksToResumeOverflow) == 0xBD40);
	static_assert(offsetof(VM, stacksToSuspend) == 0xBD48);
	static_assert(offsetof(VM, stacksToSuspendOverflow) == 0xBD50);
	static_assert(offsetof(VM, runningStacksLock) == 0xBD58);
	static_assert(offsetof(VM, allRunningStacks) == 0xBD60);
	static_assert(offsetof(VM, waitingLatentReturns) == 0xBD90);
	static_assert(offsetof(VM, nextStackID) == 0xBDC0);
	static_assert(offsetof(VM, frozenStacksLock) == 0xBDC4);
	static_assert(offsetof(VM, pendingLatentReturns) == 0xBDD0);
	static_assert(offsetof(VM, frozenStacksHead) == 0xBDE8);
	static_assert(offsetof(VM, frozenStacksCount) == 0xBDF0);
	static_assert(offsetof(VM, freezeState) == 0xBDF4);

	[[nodiscard]] inline RE::BSSpinLock& SuspendQueueLock(const VM* a_vm) noexcept
	{
		return const_cast<RE::BSSpinLock&>(MemberAt<RE::BSSpinLock>(a_vm, 0xBD30));
	}

	[[nodiscard]] inline SuspendQueue*& StacksToResume(VM* a_vm) noexcept
	{
		return MemberAt<SuspendQueue*>(a_vm, 0xBD38);
	}
	[[nodiscard]] inline SuspendQueue* StacksToResume(const VM* a_vm) noexcept
	{
		return MemberAt<SuspendQueue*>(a_vm, 0xBD38);
	}

	[[nodiscard]] inline RE::BSTArray<RE::BSScript::Internal::SuspendedStack>*& StacksToResumeOverflow(VM* a_vm) noexcept
	{
		return MemberAt<RE::BSTArray<RE::BSScript::Internal::SuspendedStack>*>(a_vm, 0xBD40);
	}
	[[nodiscard]] inline RE::BSTArray<RE::BSScript::Internal::SuspendedStack>* StacksToResumeOverflow(const VM* a_vm) noexcept
	{
		return MemberAt<RE::BSTArray<RE::BSScript::Internal::SuspendedStack>*>(a_vm, 0xBD40);
	}

	[[nodiscard]] inline SuspendQueue*& StacksToSuspend(VM* a_vm) noexcept
	{
		return MemberAt<SuspendQueue*>(a_vm, 0xBD48);
	}
	[[nodiscard]] inline SuspendQueue* StacksToSuspend(const VM* a_vm) noexcept
	{
		return MemberAt<SuspendQueue*>(a_vm, 0xBD48);
	}

	[[nodiscard]] inline RE::BSTArray<RE::BSScript::Internal::SuspendedStack>*& StacksToSuspendOverflow(VM* a_vm) noexcept
	{
		return MemberAt<RE::BSTArray<RE::BSScript::Internal::SuspendedStack>*>(a_vm, 0xBD50);
	}
	[[nodiscard]] inline RE::BSTArray<RE::BSScript::Internal::SuspendedStack>* StacksToSuspendOverflow(const VM* a_vm) noexcept
	{
		return MemberAt<RE::BSTArray<RE::BSScript::Internal::SuspendedStack>*>(a_vm, 0xBD50);
	}

	[[nodiscard]] inline RE::BSSpinLock& RunningStacksLock(const VM* a_vm) noexcept
	{
		return const_cast<RE::BSSpinLock&>(MemberAt<RE::BSSpinLock>(a_vm, 0xBD58));
	}

	[[nodiscard]] inline RE::BSTHashMap<std::uint32_t, RE::BSTSmartPointer<RE::BSScript::Stack>>& AllRunningStacks(VM* a_vm) noexcept
	{
		return MemberAt<RE::BSTHashMap<std::uint32_t, RE::BSTSmartPointer<RE::BSScript::Stack>>>(a_vm, 0xBD60);
	}
	[[nodiscard]] inline const RE::BSTHashMap<std::uint32_t, RE::BSTSmartPointer<RE::BSScript::Stack>>& AllRunningStacks(const VM* a_vm) noexcept
	{
		return MemberAt<RE::BSTHashMap<std::uint32_t, RE::BSTSmartPointer<RE::BSScript::Stack>>>(a_vm, 0xBD60);
	}

	[[nodiscard]] inline const RE::BSTHashMap<std::uint32_t, RE::BSTSmartPointer<RE::BSScript::Stack>>& WaitingLatentReturns(const VM* a_vm) noexcept
	{
		return MemberAt<RE::BSTHashMap<std::uint32_t, RE::BSTSmartPointer<RE::BSScript::Stack>>>(a_vm, 0xBD90);
	}

	[[nodiscard]] inline std::uint32_t& NextStackID(VM* a_vm) noexcept
	{
		return MemberAt<std::uint32_t>(a_vm, 0xBDC0);
	}

	[[nodiscard]] inline RE::BSSpinLock& FrozenStacksLock(const VM* a_vm) noexcept
	{
		return const_cast<RE::BSSpinLock&>(MemberAt<RE::BSSpinLock>(a_vm, 0xBDC4));
	}

	[[nodiscard]] inline RE::BSTArray<RE::msvc::unique_ptr<VM::PendingLatentReturn>>& PendingLatentReturns(VM* a_vm) noexcept
	{
		return MemberAt<RE::BSTArray<RE::msvc::unique_ptr<VM::PendingLatentReturn>>>(a_vm, 0xBDD0);
	}

	[[nodiscard]] inline RE::BSTSmartPointer<RE::BSScript::Stack>& FrozenStacksHead(VM* a_vm) noexcept
	{
		return MemberAt<RE::BSTSmartPointer<RE::BSScript::Stack>>(a_vm, 0xBDE8);
	}

	[[nodiscard]] inline std::uint32_t& FrozenStacksCount(VM* a_vm) noexcept
	{
		return MemberAt<std::uint32_t>(a_vm, 0xBDF0);
	}
	[[nodiscard]] inline std::uint32_t FrozenStacksCount(const VM* a_vm) noexcept
	{
		return MemberAt<std::uint32_t>(a_vm, 0xBDF0);
	}

	[[nodiscard]] inline REX::EnumSet<VM::FreezeState, std::uint32_t>& FreezeState(VM* a_vm) noexcept
	{
		return MemberAt<REX::EnumSet<VM::FreezeState, std::uint32_t>>(a_vm, 0xBDF4);
	}

	// Exact mod-256 ring count matching VirtualMachine::AllStacksFrozen & ProcessResumeQueue on OG/NG/AE and VR.
	[[nodiscard]] inline std::uint32_t StaticQueueCount(const SuspendQueue* a_queue) noexcept
	{
		if (!a_queue) {
			return 0;
		}
		const auto* qBytes = reinterpret_cast<const std::byte*>(a_queue);
		const std::size_t lqPtrOffset = REL::Module::IsVR() ? 0x1A80 : 0x1C80;
		const auto* lq = *reinterpret_cast<const std::byte* const*>(qBytes + lqPtrOffset);
		if (!lq) {
			return 0;
		}
		const std::size_t endOffset = REL::Module::IsVR() ? 0x1080 : 0x1100;
		const auto        fetched = *reinterpret_cast<const std::uint32_t*>(lq + 0x1000) & 0xFFu;
		const auto        end = *reinterpret_cast<const std::uint32_t*>(lq + endOffset) & 0xFFu;
		return (end >= fetched) ? (end - fetched) : ((end - fetched) + 0x100u);
	}
}
