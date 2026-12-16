// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#include "SuspendedStackManager.h"

#include "engine/BSScriptUtil.h"
#include "engine/OpenPapyrusVM.h"

namespace Engine
{
	namespace
	{
		constexpr std::uint32_t kMaxWakeDepth = 47;
		constexpr std::uint32_t kMaxMiscStacksPerUpdate = 27;

		thread_local std::uint32_t g_wakeDepth = 0;

		class WakeDepthScope final
		{
		public:
			WakeDepthScope() noexcept { ++g_wakeDepth; }
			~WakeDepthScope() noexcept { --g_wakeDepth; }

			WakeDepthScope(const WakeDepthScope&) = delete;
			WakeDepthScope& operator=(const WakeDepthScope&) = delete;
		};
	}

	SuspendedStackManager::SuspendedStackManager(OpenPapyrusVM* a_vm) : vm_(a_vm) {}

	void SuspendedStackManager::SuspendStack(
		const RE::BSScript::Internal::SuspendedStack& a_stack,
		const SuspendDetails&                         a_details)
	{
		std::lock_guard lk(lock_);
		switch (a_details.reason) {
		case SuspendReason::kObjectInit:
			if (a_details.object != nullptr) {
				objectInitStacks_[a_details.object].push(a_stack);
			} else {
				miscellaneousStacks_.push(a_stack);
			}
			break;
		case SuspendReason::kObjectFree:
			if (a_details.object != nullptr) {
				objectWaitingStacks_[a_details.object].push(a_stack);
			} else {
				miscellaneousStacks_.push(a_stack);
			}
			break;
		case SuspendReason::kNextUpdate:
			nextUpdateStacks_.push_back(a_stack);
			break;
		case SuspendReason::kOther:
		default:
			miscellaneousStacks_.push(a_stack);
			break;
		}
		totalSuspendedStacks_.fetch_add(1, std::memory_order_relaxed);
	}

	void SuspendedStackManager::OnObjectFree(
		const RE::BSTSmartPointer<RE::BSScript::Object>& a_object,
		bool                                             a_callingFromTasklets)
	{
		if (GetCurrentSuspendedStackCount() == 0 || !a_object) {
			return;
		}
		if (g_wakeDepth >= kMaxWakeDepth) {
			return;
		}

		std::vector<RE::BSScript::Internal::SuspendedStack> stacksToResume;
		{
			std::lock_guard lk(lock_);
			if (!BSScriptUtil::IsObjectFreeToLock(a_object.get())) {
				return;
			}

			bool initStacksWoken = false;
			if (auto it = objectInitStacks_.find(a_object); a_object->IsInitialized() && it != objectInitStacks_.end()) {
				initStacksWoken = true;
				while (!it->second.empty()) {
					stacksToResume.push_back(std::move(it->second.front()));
					it->second.pop();
					totalSuspendedStacks_.fetch_sub(1, std::memory_order_relaxed);
				}
				objectInitStacks_.erase(it);
			}

			if (!initStacksWoken) {
				if (auto it = objectWaitingStacks_.find(a_object); it != objectWaitingStacks_.end() && !it->second.empty()) {
					stacksToResume.push_back(std::move(it->second.front()));
					it->second.pop();
					totalSuspendedStacks_.fetch_sub(1, std::memory_order_relaxed);
					if (it->second.empty()) {
						objectWaitingStacks_.erase(it);
					}
				}
			}
		}

		if (stacksToResume.empty()) {
			return;
		}

		const WakeDepthScope depthScope;
		for (auto& suspended : stacksToResume) {
			vm_->AttemptStackResume(suspended, a_callingFromTasklets);
		}
	}

	void SuspendedStackManager::Update(bool a_callingFromTasklets)
	{
		if (GetCurrentSuspendedStackCount() == 0) {
			return;
		}

		std::vector<RE::BSScript::Internal::SuspendedStack> stacksToResume;
		{
			std::lock_guard lk(lock_);

			for (auto it = objectInitStacks_.begin(); it != objectInitStacks_.end();) {
				const auto& obj = it->first;
				auto&       stacks = it->second;
				if (obj && obj->IsInitialized() && BSScriptUtil::IsObjectFreeToLock(obj.get())) {
					while (!stacks.empty()) {
						stacksToResume.push_back(std::move(stacks.front()));
						stacks.pop();
						totalSuspendedStacks_.fetch_sub(1, std::memory_order_relaxed);
					}
					it = objectInitStacks_.erase(it);
				} else {
					++it;
				}
			}

			for (auto it = objectWaitingStacks_.begin(); it != objectWaitingStacks_.end();) {
				const auto& obj = it->first;
				auto&       stacks = it->second;
				if (obj && BSScriptUtil::IsObjectFreeToLock(obj.get())) {
					stacksToResume.push_back(std::move(stacks.front()));
					stacks.pop();
					totalSuspendedStacks_.fetch_sub(1, std::memory_order_relaxed);
					if (stacks.empty()) {
						it = objectWaitingStacks_.erase(it);
						continue;
					}
				}
				++it;
			}

			std::uint32_t miscPopped = 0;
			while (!miscellaneousStacks_.empty() && miscPopped < kMaxMiscStacksPerUpdate) {
				stacksToResume.push_back(std::move(miscellaneousStacks_.front()));
				miscellaneousStacks_.pop();
				totalSuspendedStacks_.fetch_sub(1, std::memory_order_relaxed);
				++miscPopped;
			}
		}

		for (auto& suspended : stacksToResume) {
			vm_->AttemptStackResume(suspended, a_callingFromTasklets);
		}
	}

	std::vector<RE::BSScript::Internal::SuspendedStack> SuspendedStackManager::ExtractAllSuspendedStacks()
	{
		std::vector<RE::BSScript::Internal::SuspendedStack> result;
		{
			std::lock_guard lk(lock_);
			for (auto& [obj, stacks] : objectInitStacks_) {
				while (!stacks.empty()) {
					result.push_back(std::move(stacks.front()));
					stacks.pop();
					totalSuspendedStacks_.fetch_sub(1, std::memory_order_relaxed);
				}
			}
			objectInitStacks_.clear();

			for (auto& [obj, stacks] : objectWaitingStacks_) {
				while (!stacks.empty()) {
					result.push_back(std::move(stacks.front()));
					stacks.pop();
					totalSuspendedStacks_.fetch_sub(1, std::memory_order_relaxed);
				}
			}
			objectWaitingStacks_.clear();

			while (!miscellaneousStacks_.empty()) {
				result.push_back(std::move(miscellaneousStacks_.front()));
				miscellaneousStacks_.pop();
				totalSuspendedStacks_.fetch_sub(1, std::memory_order_relaxed);
			}

			for (auto& entry : nextUpdateStacks_) {
				result.push_back(std::move(entry));
				totalSuspendedStacks_.fetch_sub(1, std::memory_order_relaxed);
			}
			nextUpdateStacks_.clear();
		}
		return result;
	}

	std::vector<RE::BSScript::Internal::SuspendedStack> SuspendedStackManager::TakeNextUpdateStacks()
	{
		std::vector<RE::BSScript::Internal::SuspendedStack> result;
		{
			std::lock_guard lk(lock_);
			if (nextUpdateStacks_.empty()) {
				return result;
			}
			result.swap(nextUpdateStacks_);
			totalSuspendedStacks_.fetch_sub(static_cast<std::uint32_t>(result.size()), std::memory_order_relaxed);
		}
		return result;
	}

	void SuspendedStackManager::ReturnNextUpdateStacks(
		std::vector<RE::BSScript::Internal::SuspendedStack>& a_stacks,
		std::size_t                                          a_first)
	{
		if (a_first >= a_stacks.size()) {
			return;
		}
		const auto count = a_stacks.size() - a_first;

		std::lock_guard lk(lock_);
		nextUpdateStacks_.insert(
			nextUpdateStacks_.begin(),
			std::make_move_iterator(a_stacks.begin() + static_cast<std::ptrdiff_t>(a_first)),
			std::make_move_iterator(a_stacks.end()));
		totalSuspendedStacks_.fetch_add(static_cast<std::uint32_t>(count), std::memory_order_relaxed);
	}

	std::uint32_t SuspendedStackManager::GetCurrentSuspendedStackCount() const noexcept
	{
		return totalSuspendedStacks_.load(std::memory_order_relaxed);
	}
}
