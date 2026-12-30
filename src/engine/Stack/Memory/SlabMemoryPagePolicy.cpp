// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#include "SlabMemoryPagePolicy.h"

namespace
{
	using RE::BSScript::IMemoryPagePolicy;
	using RE::BSScript::MemoryPage;

	// Verified from SimpleAllocMemoryPagePolicy::AllocatePage in Fallout 4:
	// AllocationStatus: 0 = kSuccess, 1 = kFailed, 2 = kOutOfMemory
	// NewPageStrategy:  0 = kNormal,  1 = kIgnoreMemoryLimit
	inline constexpr auto kAllocSuccess = static_cast<IMemoryPagePolicy::AllocationStatus>(0);
	inline constexpr auto kAllocFailed = static_cast<IMemoryPagePolicy::AllocationStatus>(1);
	inline constexpr auto kAllocOutOfMemory = static_cast<IMemoryPagePolicy::AllocationStatus>(2);
	inline constexpr auto kStrategyIgnoreMemoryLimit = static_cast<IMemoryPagePolicy::NewPageStrategy>(1);

	constexpr std::size_t BlockBytes(std::uint32_t a_pageSize) noexcept
	{
		return static_cast<std::size_t>(a_pageSize) + sizeof(std::uint32_t);
	}

	MemoryPage* TakePage(RE::BSTAutoPointer<MemoryPage>& a_pointer) noexcept
	{
		auto* page = a_pointer.get();
		// Clear the internal pointer without triggering BSTAutoPointer deletion.
		std::memset(&a_pointer, 0, sizeof(a_pointer));
		return page;
	}

	void SetPage(RE::BSTAutoPointer<MemoryPage>& a_pointer, MemoryPage* a_page) noexcept
	{
		std::memcpy(&a_pointer, &a_page, sizeof(MemoryPage*));
	}
}

namespace Engine
{
	SlabMemoryPagePolicy& SlabMemoryPagePolicy::GetSingleton()
	{
		static auto* instance = new SlabMemoryPagePolicy();
		return *instance;
	}

	SlabMemoryPagePolicy::SlabMemoryPagePolicy()
	{
		freeSlabs_.reserve(MAX_CACHED_SLABS);
		logger::info("SlabMemoryPagePolicy initialized: {} B slabs, {} MB cap, {} cached slabs, {} max stack depth"sv,
			SLAB_PAGE_SIZE, MAX_ALLOCATED_BYTES / (1024 * 1024), MAX_CACHED_SLABS, MAX_STACK_DEPTH);
	}

	std::uint32_t SlabMemoryPagePolicy::MaximumPageSize() const
	{
		return std::numeric_limits<std::uint32_t>::max();
	}

	std::uint32_t SlabMemoryPagePolicy::MaximumStackDepth() const
	{
		return MAX_STACK_DEPTH;
	}

	IMemoryPagePolicy::AllocationStatus SlabMemoryPagePolicy::AllocatePage(
		std::uint32_t                   a_sizeInBytes,
		NewPageStrategy                 a_strategy,
		RE::BSTAutoPointer<MemoryPage>& a_newPage)
	{
		if (a_newPage.get() != nullptr) {
			DisposePage(a_newPage);
		}

		const std::uint32_t pageSize = a_sizeInBytes <= SLAB_PAGE_SIZE ? SLAB_PAGE_SIZE : a_sizeInBytes;
		const std::size_t   block = BlockBytes(pageSize);

		MemoryPage* page = nullptr;
		{
			std::lock_guard lk(lock_);

			const auto allocated = allocatedBytes_.load(std::memory_order_relaxed);
			if (a_strategy != kStrategyIgnoreMemoryLimit && allocated + block > MAX_ALLOCATED_BYTES) {
				return kAllocOutOfMemory;
			}

			const auto total = allocated + block;
			allocatedBytes_.store(total, std::memory_order_relaxed);
			if (total > peakAllocatedBytes_.load(std::memory_order_relaxed)) {
				peakAllocatedBytes_.store(total, std::memory_order_relaxed);
			}

			if (pageSize == SLAB_PAGE_SIZE && !freeSlabs_.empty()) {
				page = freeSlabs_.back();
				freeSlabs_.pop_back();
			}
		}

		if (!page) {
			page = CreatePage(pageSize);
			if (!page) {
				std::lock_guard lk(lock_);
				const auto      allocated = allocatedBytes_.load(std::memory_order_relaxed);
				allocatedBytes_.store(allocated > block ? allocated - block : 0, std::memory_order_relaxed);
				return kAllocFailed;
			}
		}

		SetPage(a_newPage, page);
		return kAllocSuccess;
	}

	IMemoryPagePolicy::AllocationStatus SlabMemoryPagePolicy::GetLargestAvailablePage(
		RE::BSTAutoPointer<MemoryPage>& a_newPage)
	{
		if (a_newPage.get() != nullptr) {
			DisposePage(a_newPage);
		}
		return kAllocOutOfMemory;
	}

	void SlabMemoryPagePolicy::DisposePage(RE::BSTAutoPointer<MemoryPage>& a_oldPage)
	{
		if (a_oldPage.get() == nullptr) {
			return;
		}

		auto* const         page = TakePage(a_oldPage);
		const std::uint32_t pageSize = page->pageSize;
		const std::size_t   block = BlockBytes(pageSize);
		const bool          isSlab = (pageSize == SLAB_PAGE_SIZE);

		if (isSlab) {
			std::memset(page->buf, 0, pageSize);
		}

		{
			std::lock_guard lk(lock_);
			const auto      allocated = allocatedBytes_.load(std::memory_order_relaxed);
			allocatedBytes_.store(allocated > block ? allocated - block : 0, std::memory_order_relaxed);

			if (isSlab && freeSlabs_.size() < MAX_CACHED_SLABS) {
				freeSlabs_.push_back(page);
				return;
			}
		}

		FreePage(page);
	}

	MemoryPage* SlabMemoryPagePolicy::CreatePage(std::uint32_t a_pageSize)
	{
		auto* const raw = RE::MemoryManager::GetSingleton().Allocate(BlockBytes(a_pageSize), 0, false);
		if (!raw) {
			return nullptr;
		}
		auto* const page = static_cast<MemoryPage*>(raw);
		page->pageSize = a_pageSize;
		std::memset(page->buf, 0, a_pageSize);
		return page;
	}

	void SlabMemoryPagePolicy::FreePage(MemoryPage* a_page)
	{
		RE::MemoryManager::GetSingleton().Deallocate(a_page, false);
	}
}
