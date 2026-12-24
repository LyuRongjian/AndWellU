#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace WyAttribSnapshot
{
	constexpr size_t PageSize = 0x400;
	struct Page
	{
		std::array<uint8_t, PageSize> bytes;
	};
	static_assert(sizeof(Page) == PageSize);
	// OE399 C1: page-write-watch epochs for display-list recorded snapshots.
	// While a watched page stays PROT_READ with the same epoch as at record time, its RAM bytes are
	// unchanged and the recorded snapshot is still an exact match (no per-replay byte compare needed).
	struct WatchEpochs
	{
		uintptr_t hostBase{};
		uint32_t hostPageSize{};
		std::vector<uint32_t> epochs;
	};

	struct Data
	{
		size_t size;
		const Page* singlePage{};
		std::vector<std::shared_ptr<const Page>> pages;

		size_t pageCount() const { return singlePage ? 1 : pages.size(); }
		const Page* page(size_t index) const { return singlePage ? singlePage : pages[index].get(); }
	};
	struct SmallData : Data
	{
		Page storage;
	};
	using Ref = std::shared_ptr<const Data>;

	// OE399 C1 temporary validation counters (watch fast-path clean/dirty decisions, plus diag disagreements).
	void GetLazyWatchDiagCounts(uint64_t& lazyClean, uint64_t& lazyDirty, uint64_t& diagSafeDirty, uint64_t& diagUnsafeMiss);

	inline Ref Capture(const Ref& previous, const void* input, size_t size)
	{
		const auto* src = static_cast<const uint8_t*>(input);
		const size_t count = (size + PageSize - 1) / PageSize;
		const bool sameSize = previous && previous->size == size;
		if (size <= PageSize)
		{
			if (sameSize && std::memcmp(previous->page(0)->bytes.data(), src, size) == 0)
				return previous;
			auto next = std::make_shared<SmallData>();
			next->size = size;
			next->singlePage = &next->storage;
			std::memcpy(next->storage.bytes.data(), src, size);
			return next;
		}
		std::vector<size_t> changed;
		for (size_t i = 0; i < count; ++i)
		{
			const size_t offset = i * PageSize;
			const size_t length = std::min(PageSize, size - offset);
			if (sameSize && std::memcmp(previous->page(i)->bytes.data(), src + offset, length) == 0)
				continue;
			changed.push_back(i);
		}
		if (changed.empty())
			return previous;
		auto next = std::make_shared<Data>();
		next->size = size;
		if (sameSize)
			next->pages = previous->pages;
		else
			next->pages.resize(count);
		constexpr size_t PagesPerAllocation = 64;
		for (size_t begin = 0; begin < changed.size(); begin += PagesPerAllocation)
		{
			const size_t countInAllocation = std::min(PagesPerAllocation, changed.size() - begin);
			std::shared_ptr<Page[]> storage(new Page[countInAllocation]);
			for (size_t j = 0; j < countInAllocation; ++j)
			{
				const size_t i = changed[begin + j];
				const size_t offset = i * PageSize;
				const size_t length = std::min(PageSize, size - offset);
				std::memcpy(storage[j].bytes.data(), src + offset, length);
				next->pages[i] = std::shared_ptr<const Page>(storage, &storage[j]);
			}
		}
		return next;
	}
}
