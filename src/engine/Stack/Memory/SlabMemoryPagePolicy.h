// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace RE::BSScript
{
	// Fallout 4 MemoryPage layout (verified from SimpleAllocMemoryPagePolicy::DisposePage):
	// uint32_t pageSize at +0x00 followed directly by page data bytes.
	class MemoryPage
	{
	public:
		std::uint32_t pageSize;
		char          buf[0];
	};
}

namespace Engine
{
	// Slab stack memory policy replacing Fallout 4's SimpleAllocMemoryPagePolicy.
	// Hands each stack a 2 KB slab page (recycled via a zeroed cache of about 8 MB),
	// caps total live stack memory at 200 MB (LoadGame exempt), and raises MaximumStackDepth to 2000.
	class SlabMemoryPagePolicy final : public RE::BSScript::IMemoryPagePolicy
	{
	public:
		static constexpr std::uint32_t SLAB_PAGE_SIZE = 2048;
		static constexpr std::uint32_t MAX_STACK_DEPTH = 2000;
		static constexpr std::size_t   MAX_ALLOCATED_BYTES = 200ull * 1024 * 1024;
		static constexpr std::size_t   MAX_CACHED_SLABS = 4093;

		static_assert(SLAB_PAGE_SIZE % 16 == 0 && SLAB_PAGE_SIZE >= 0x40 + 16);

		static SlabMemoryPagePolicy& GetSingleton();

		SlabMemoryPagePolicy(const SlabMemoryPagePolicy&) = delete;
		SlabMemoryPagePolicy(SlabMemoryPagePolicy&&) = delete;
		SlabMemoryPagePolicy& operator=(const SlabMemoryPagePolicy&) = delete;
		SlabMemoryPagePolicy& operator=(SlabMemoryPagePolicy&&) = delete;

		// IMemoryPagePolicy
		std::uint32_t    MaximumPageSize() const override;
		std::uint32_t    MaximumStackDepth() const override;
		AllocationStatus AllocatePage(std::uint32_t a_sizeInBytes, NewPageStrategy a_strategy, RE::BSTAutoPointer<RE::BSScript::MemoryPage>& a_newPage) override;
		AllocationStatus GetLargestAvailablePage(RE::BSTAutoPointer<RE::BSScript::MemoryPage>& a_newPage) override;
		void             DisposePage(RE::BSTAutoPointer<RE::BSScript::MemoryPage>& a_oldPage) override;

		[[nodiscard]] std::size_t GetAllocatedBytes() const noexcept { return allocatedBytes_.load(std::memory_order_relaxed); }
		[[nodiscard]] std::size_t GetPeakAllocatedBytes() const noexcept { return peakAllocatedBytes_.load(std::memory_order_relaxed); }

	private:
		SlabMemoryPagePolicy();

		static RE::BSScript::MemoryPage* CreatePage(std::uint32_t a_pageSize);
		static void                      FreePage(RE::BSScript::MemoryPage* a_page);

		std::mutex                             lock_;
		std::vector<RE::BSScript::MemoryPage*> freeSlabs_;
		std::atomic<std::size_t>               allocatedBytes_{ 0 };
		std::atomic<std::size_t>               peakAllocatedBytes_{ 0 };
	};
}
