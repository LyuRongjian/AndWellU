#pragma once

// OE382: pure state helpers for the 720p depth shadow snapshot prototype.
// Kept independent of Vulkan so the correctness rules (per-snapshot clean versions,
// lifecycle/eviction, and in-flight deferred release) can be unit-tested on-device.

#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

namespace AndWellUD720
{
	constexpr uint32_t kFormatD32Sfloat = 126u; // VK_FORMAT_D32_SFLOAT

	struct EligibilityParams
	{
		bool isDepth{};
		uint32_t vkFormat{};
		bool hasStencil{};
		uint32_t width{};
		uint32_t height{};
		uint32_t mipLevels{};
		uint32_t depth{};
		bool is2D{};
		size_t compatibleRelations{};
		size_t dataOverlaps{};
		bool aliasTrackingEnabled{}; // all overlapping textures' write counters are watched
		bool reloadFromDynamic{};
	};

	inline bool IsEligible(const EligibilityParams& p)
	{
		return p.isDepth &&
			p.vkFormat == kFormatD32Sfloat &&
			!p.hasStencil &&
			p.width == 1280 && p.height == 720 &&
			p.mipLevels == 1 && p.depth == 1 &&
			p.is2D &&
			p.compatibleRelations == 0 &&
			(p.dataOverlaps == 0 || p.aliasTrackingEnabled) &&
			!p.reloadFromDynamic;
	}

	struct SnapshotKey
	{
		uint64_t textureId{};
		uint32_t commandBufferSlot{};
		uint32_t swizzle{};

		bool operator<(const SnapshotKey& other) const
		{
			if (textureId != other.textureId)
				return textureId < other.textureId;
			if (commandBufferSlot != other.commandBufferSlot)
				return commandBufferSlot < other.commandBufferSlot;
			return swizzle < other.swizzle;
		}
		bool operator==(const SnapshotKey& other) const
		{
			return textureId == other.textureId && commandBufferSlot == other.commandBufferSlot && swizzle == other.swizzle;
		}
	};

	struct SnapshotEntry
	{
		SnapshotKey key{};
		uint64_t uid{};
		uint64_t cleanGen{};
		uint64_t lastUse{};
		bool hasCopy{};
	};

	struct AcquireResult
	{
		SnapshotEntry entry{};
		bool needsCopy{ true };
		std::vector<SnapshotEntry> evicted;
	};

	// Each key owns its own clean generation. Marking snapshot B clean must never make
	// snapshot A look clean, even if both key entries point at the same texture version.
	class SnapshotBook
	{
	public:
		explicit SnapshotBook(size_t maxEntries = 64)
			: m_maxEntries(maxEntries == 0 ? 1 : maxEntries)
		{}

		AcquireResult Acquire(const SnapshotKey& key, uint64_t currentGen)
		{
			AcquireResult result;
			auto it = m_entries.find(key);
			if (it != m_entries.end())
			{
				it->second.lastUse = ++m_useSeq;
				result.entry = it->second;
				result.needsCopy = !it->second.hasCopy || it->second.cleanGen != currentGen;
				return result;
			}
			while (!m_entries.empty() && m_entries.size() >= m_maxEntries)
			{
				auto victim = m_entries.begin();
				for (auto scan = m_entries.begin(); scan != m_entries.end(); ++scan)
				{
					if (scan->second.lastUse < victim->second.lastUse)
						victim = scan;
				}
				result.evicted.push_back(victim->second);
				m_entries.erase(victim);
			}
			SnapshotEntry entry{};
			entry.key = key;
			entry.uid = m_nextUid++;
			entry.cleanGen = 0;
			entry.lastUse = ++m_useSeq;
			entry.hasCopy = false;
			m_entries.emplace(key, entry);
			result.entry = entry;
			result.needsCopy = true;
			return result;
		}

		bool MarkClean(const SnapshotKey& key, uint64_t uid, uint64_t currentGen)
		{
			auto it = m_entries.find(key);
			if (it == m_entries.end() || it->second.uid != uid)
				return false;
			it->second.cleanGen = currentGen;
			it->second.hasCopy = true;
			return true;
		}

		std::vector<SnapshotEntry> ReleaseTexture(uint64_t textureId)
		{
			std::vector<SnapshotEntry> released;
			for (auto it = m_entries.begin(); it != m_entries.end();)
			{
				if (it->second.key.textureId == textureId)
				{
					released.push_back(it->second);
					it = m_entries.erase(it);
				}
				else
				{
					++it;
				}
			}
			return released;
		}

		std::vector<SnapshotEntry> Clear()
		{
			std::vector<SnapshotEntry> released;
			released.reserve(m_entries.size());
			for (const auto& it : m_entries)
				released.push_back(it.second);
			m_entries.clear();
			return released;
		}

		size_t Size() const
		{
			return m_entries.size();
		}

	private:
		size_t m_maxEntries{};
		uint64_t m_nextUid{ 1 };
		uint64_t m_useSeq{};
		std::map<SnapshotKey, SnapshotEntry> m_entries;
	};

	// Deferred release queue matching VulkanRenderer::HasCommandBufferFinished():
	// a resource is safe to destroy only when finishedCount > commandBufferId.
	template<typename T>
	class DeferredFreeQueue
	{
	public:
		void Push(T item, uint64_t commandBufferId)
		{
			m_items.push_back({ item, commandBufferId });
		}

		template<typename Fn>
		void Drain(uint64_t finishedCount, Fn&& release)
		{
			for (auto it = m_items.begin(); it != m_items.end();)
			{
				if (finishedCount > it->commandBufferId)
				{
					release(it->item);
					it = m_items.erase(it);
				}
				else
				{
					++it;
				}
			}
		}

		template<typename Fn>
		void Clear(Fn&& release)
		{
			for (const auto& item : m_items)
				release(item.item);
			m_items.clear();
		}

		size_t Size() const
		{
			return m_items.size();
		}

	private:
		struct Item
		{
			T item{};
			uint64_t commandBufferId{};
		};
		std::vector<Item> m_items;
	};
}