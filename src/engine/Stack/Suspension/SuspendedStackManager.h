// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace Engine
{
	class OpenPapyrusVM;

	enum class SuspendReason
	{
		kObjectInit,  // Waiting for object to finish initializing
		kObjectFree,  // Waiting for another stack to release object lock
		kOther,       // Out of memory or initializer wait
		kNextUpdate,  // Native call moved to the next Update (object already used this Update, window closed,
		              // polling reader, or the native asked to be retried)
		kTaskletPhase // Game native callable from tasklets, waiting for the next tasklet phase to run inline
	};

	// A native call a worker could not run, read and checked on that worker: the update thread then only locks the
	// object, pushes the frame and runs the function. Kept beside the stack, which waits as a parked call would.
	struct PreparedCall
	{
		RE::BSScript::Internal::IFuncCallQuery::CallType  callType{};
		RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> objectTypeInfo{};
		RE::BSFixedString                                 fnName{};
		RE::BSScript::Variable                            self{};       // typed to the type that declares the function
		RE::BSFixedString                                 selfState{};  // the object's state when the function was found
		RE::BSTSmartPointer<RE::BSScript::IFunction>      function{};
		std::vector<RE::BSScript::Variable>               args{};       // already checked against the function
	};

	struct HeldPreparedCall
	{
		RE::BSScript::Internal::SuspendedStack entry{};
		std::unique_ptr<PreparedCall>          call{};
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
		// Wakes waiters whose object became free, then retries the other parked stacks in arrival order within
		// a_budgetMS (at least a few per Update; all of them when a_unlimited). The rest keep their place in line.
		void Update(bool a_callingFromTasklets, float a_budgetMS, bool a_unlimited);

		std::vector<RE::BSScript::Internal::SuspendedStack> ExtractAllSuspendedStacks();

		// Takes the stacks parked with kNextUpdate so far, in arrival order. Stacks parked while the caller
		// resumes these land in a fresh queue, so one call never drains its own re-parks.
		std::vector<RE::BSScript::Internal::SuspendedStack> TakeNextUpdateStacks();

		// Puts back the entries from a_first onward, ahead of anything parked since the take, keeping their order.
		void ReturnNextUpdateStacks(std::vector<RE::BSScript::Internal::SuspendedStack>& a_stacks, std::size_t a_first);

		// Calls prepared on workers for the update thread, in arrival order, and the matching put-back.
		void                          HoldPreparedCall(const RE::BSScript::Internal::SuspendedStack& a_stack, std::unique_ptr<PreparedCall> a_call);
		std::vector<HeldPreparedCall> TakePreparedCalls();
		void                          ReturnPreparedCalls(std::vector<HeldPreparedCall>& a_calls, std::size_t a_first);
		[[nodiscard]] bool            HasPreparedCalls() const noexcept { return preparedCount_.load(std::memory_order_relaxed) != 0; }
		[[nodiscard]] std::size_t     GetPreparedCallCount() const noexcept { return preparedCount_.load(std::memory_order_relaxed); }

		// Same pair for stacks waiting for the next tasklet phase.
		std::vector<RE::BSScript::Internal::SuspendedStack> TakeTaskletPhaseStacks();
		void ReturnTaskletPhaseStacks(std::vector<RE::BSScript::Internal::SuspendedStack>& a_stacks, std::size_t a_first);
		[[nodiscard]] bool HasTaskletPhaseStacks();

		[[nodiscard]] std::uint32_t GetCurrentSuspendedStackCount() const noexcept;
		// True while any stack waits for an object to finish initializing or to be unlocked.
		[[nodiscard]] bool HasObjectWaiters() const noexcept { return objectWaiters_.load(std::memory_order_relaxed) != 0; }
		// Stacks waiting for the next Update and stacks in the general waiting list.
		[[nodiscard]] std::pair<std::size_t, std::size_t> GetNextUpdateAndOtherCounts();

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
		std::deque<RE::BSScript::Internal::SuspendedStack>  miscellaneousStacks_;
		std::vector<RE::BSScript::Internal::SuspendedStack> nextUpdateStacks_;
		std::vector<RE::BSScript::Internal::SuspendedStack> taskletPhaseStacks_;
		std::mutex                                          preparedLock_;  // taken after lock_ when both are needed
		std::deque<HeldPreparedCall>                        preparedCalls_;
		std::atomic<std::size_t>                            preparedCount_{ 0 };
		std::atomic<std::uint32_t>                          totalSuspendedStacks_{ 0 };
		std::atomic<std::uint32_t>                          objectWaiters_{ 0 };
	};
}
