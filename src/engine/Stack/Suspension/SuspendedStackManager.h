// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace Engine
{
	class OpenPapyrusVM;

	enum class SuspendReason
	{
		kObjectInit,  // Waiting for object to finish initializing
		kObjectFree,  // Waiting for another stack to release object lock
		kOther,       // Out of memory, native retry, polling reader, or initializer wait
		kNextUpdate   // Native call moved to the next Update (object already used this Update, or window closed)
	};

	struct ObjectSmartPtrHash
	{
		std::size_t operator()(const RE::BSTSmartPointer<RE::BSScript::Object>& a_ptr) const noexcept
		{
			return std::hash<const RE::BSScript::Object*>{}(a_ptr.get());
		}
	};

	struct ObjectSmartPtrEqual
	{
		bool operator()(
			const RE::BSTSmartPointer<RE::BSScript::Object>& a_lhs,
			const RE::BSTSmartPointer<RE::BSScript::Object>& a_rhs) const noexcept
		{
			return a_lhs.get() == a_rhs.get();
		}
	};

	// Event-based stack suspension manager: parks stacks per object and wakes waiters immediately
	// when a function call or return releases an object lock, with a per-Update catch-all sweep.
	class SuspendedStackManager
	{
	public:
		struct SuspendDetails
		{
			SuspendReason                            reason{ SuspendReason::kOther };
			RE::BSTSmartPointer<RE::BSScript::Object> object{};
		};

		explicit SuspendedStackManager(OpenPapyrusVM* a_vm);
		~SuspendedStackManager() = default;

		SuspendedStackManager(const SuspendedStackManager&) = delete;
		SuspendedStackManager(SuspendedStackManager&&) = delete;
		SuspendedStackManager& operator=(const SuspendedStackManager&) = delete;
		SuspendedStackManager& operator=(SuspendedStackManager&&) = delete;

		void SuspendStack(const RE::BSScript::Internal::SuspendedStack& a_stack, const SuspendDetails& a_details);
		void OnObjectFree(const RE::BSTSmartPointer<RE::BSScript::Object>& a_object, bool a_callingFromTasklets);
		void Update(bool a_callingFromTasklets);

		std::vector<RE::BSScript::Internal::SuspendedStack> ExtractAllSuspendedStacks();

		// Takes the stacks parked with kNextUpdate so far, in arrival order. Stacks parked while the caller
		// resumes these land in a fresh queue, so one call never drains its own re-parks.
		std::vector<RE::BSScript::Internal::SuspendedStack> TakeNextUpdateStacks();

		// Puts back the entries from a_first onward, ahead of anything parked since the take, keeping their order.
		void ReturnNextUpdateStacks(std::vector<RE::BSScript::Internal::SuspendedStack>& a_stacks, std::size_t a_first);

		[[nodiscard]] std::uint32_t GetCurrentSuspendedStackCount() const noexcept;

	private:
		using ObjectWaitMap = std::unordered_map<
			RE::BSTSmartPointer<RE::BSScript::Object>,
			std::queue<RE::BSScript::Internal::SuspendedStack>,
			ObjectSmartPtrHash,
			ObjectSmartPtrEqual>;

		OpenPapyrusVM*                                      vm_;
		std::mutex                                          lock_;
		ObjectWaitMap                                       objectInitStacks_;
		ObjectWaitMap                                       objectWaitingStacks_;
		std::queue<RE::BSScript::Internal::SuspendedStack>  miscellaneousStacks_;
		std::vector<RE::BSScript::Internal::SuspendedStack> nextUpdateStacks_;
		std::atomic<std::uint32_t>                          totalSuspendedStacks_{ 0 };
	};
}
